#pragma once
// The speculative translation of the calling thread (KYTY_SPECULATE, docs/PARALLEL-TRANSLATION.md), as the caches
// see it. A speculation records the GPU work of a graphics command buffer into its own command buffers without
// changing what other translations see: what the work needs from the shared caches is noted here and done when the
// translation is committed, in guest order, before its command buffers are submitted (uploads of the ranges it
// reads, page-table preparation for its BDA reads), or after them (the ranges it writes become GPU-owned, image
// layouts, guest memory writes of the command processor). Its own later decisions see those notes (a range it will
// upload counts as clean, one it writes as GPU-modified, an image as its work left it).
//
// A packet whose translation needs more (a buffer or image to create, a texture to upload, a program to compile,
// the normal path) is refused (Refuse). A draw or dispatch the speculation cannot take becomes a hole: the work
// recorded so far is a segment, the commit translates the packet the normal way between it and the next segment.
// At any other refused packet the speculation stops; what it recorded before is committed and the command buffer is
// translated on from there.

#include "common/guardedCopy.h"
#include "common/slotVector.h"
#include "graphics/host_gpu/graphicContext.h"
#include "graphics/host_gpu/rangeSet.h"
#include "graphics/host_gpu/regionDefinitions.h"
#include "label-pages.h"
#include "live-switch.h"
#include "mode-toggle.h"
#include "write-guard.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <immintrin.h>
#include <iterator>
#include <memory>
#include <mutex>
#include <new>
#include <set>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

extern "C" {
extern volatile std::atomic_uint32_t kyty_local_speculate_mode; // KYTY_SPECULATE (performance-switches.h)
}

namespace Libs::LibKernel::Memory {
bool ReadFaults(uint64_t vaddr, uint64_t size);                       // (kernel/memory.h)
bool TryReadBackingToHost(uint64_t vaddr, void* data, uint64_t size); // (kernel/memory.h)
bool BackingView(uint64_t* base, uint64_t* size);                     // (kernel/memory.h)
} // namespace Libs::LibKernel::Memory

namespace Libs::Graphics {
class Image;
class StreamBuffer;
class Speculation;
} // namespace Libs::Graphics

namespace Libs::Graphics::Spec {

struct Range {
	uint64_t begin = 0, end = 0;
};
// (KYTY_SPECULATE=4, State::read_values_on) The bytes a clean read of at most MaxBytes gave the translation, at their
// guest address.
struct ReadValue {
	static constexpr uint32_t     MaxBytes = 64;
	uint64_t                      address  = 0;
	uint32_t                      size     = 0;
	std::array<uint8_t, MaxBytes> bytes {};
};

// A guest memory write of the command processor (a label) or a copy made on the CPU (a linear copy:
// BufferCache::CopyBuffer), applied at commit in order.
enum class HostWriteKind : uint8_t { Other, LinearCopy };
struct MemoryWrite {
	uint64_t address = 0;
	uint64_t value   = 0; // a copy's source address
	uint32_t size    = 0; // 4 or 8; a copy's bytes
	bool     copy    = false;
	bool     gpu     = false; // (a copy its commit makes as the in-order GPU copy, BufferCache::CopyBuffer: mode 4)
	HostWriteKind host_kind = HostWriteKind::Other;
};

// The guest buffer bases and offsets, including each parent indirect-buffer packet.
struct CopyCursor {
	static constexpr size_t MaxDepth = 8;
	std::array<const uint32_t*, MaxDepth> buffers {};
	std::array<uint32_t, MaxDepth> offsets {}; // offset + 1, zero for an unused level
	bool operator==(const CopyCursor&) const = default;
};
struct CopyOutcome {
	uint64_t dst = 0, src = 0, bytes = 0;
	bool gpu = false;
};
extern thread_local CopyOutcome* t_copy_outcome;
inline void ReportLinearCopy(uint64_t dst, uint64_t src, uint64_t bytes, bool gpu) {
	if (t_copy_outcome != nullptr) {
		*t_copy_outcome = {dst, src, bytes, gpu};
	}
}
// Set before the mode-4 workers can take jobs, cleared after they quiesce.
extern std::atomic_bool g_copy_forward_active;
[[nodiscard]] inline bool CopyForwardActive() {
	return g_copy_forward_active.load(std::memory_order_relaxed);
}
[[nodiscard]] inline bool CopyForwardWriter(uint32_t queue) {
	return CopyForwardActive() && queue == 0;
}
[[nodiscard]] inline bool CopyForwardReader(uint32_t queue) {
	return CopyForwardActive() && queue != 0;
}
struct CopyDispatch {
	CopyCursor cursor;
	CopyOutcome copy;
	size_t write = SIZE_MAX;
};
struct CopyCompletion {
	static constexpr uint64_t Pending = UINT64_MAX, Invalid = UINT64_MAX - 1;
	std::atomic<uint64_t> effects_end {Pending};
	std::atomic<uint32_t> readers {0};
};
// SharedEffects owns the slots. A retired slot can be reused once the last reader releases it.
struct CopyToken {
	CopyCompletion* completion = nullptr;
	CopyToken() = default;
	explicit CopyToken(CopyCompletion& slot): completion(&slot) {
		completion->readers.fetch_add(1, std::memory_order_relaxed);
	}
	CopyToken(CopyToken&& other) noexcept: completion(std::exchange(other.completion, nullptr)) {}
	CopyToken& operator=(CopyToken&& other) noexcept {
		std::swap(completion, other.completion);
		return *this;
	}
	~CopyToken() {
		if (completion != nullptr) {
			completion->readers.fetch_sub(1, std::memory_order_release);
		}
	}
};
struct ForwardedRead {
	static constexpr size_t MaxDepth = 4;
	uint64_t address, size, offset;
	std::array<CopyToken, MaxDepth> writers;
};

// A word read from the pending guest memory writes of a speculation before it (State::previous), and a wait
// found satisfied: the commit checks memory still holds that word / the wait is still satisfied before the segment.
struct ChainRead {
	uint64_t address = 0;
	uint32_t value   = 0;
};
struct WaitCheck {
	uint64_t address = 0, reference = 0, mask = 0;
	uint32_t function = 0, bytes = 4;
};
// Words read from its own pending guest memory writes (Resolve, ReadCopyRun): `bytes` at `address`, as the write
// `entry` (an index of State::writes) gave them, the words taken at `words` in State::journal_words.
struct JournalRead {
	uint64_t address = 0;
	size_t   entry   = 0;
	uint32_t words   = 0;
	uint32_t bytes   = 0;
};

// The notes' counts: a segment's notes are those after the previous segment's counts, up to its own.
struct Counts {
	size_t current = 0, written = 0, bda = 0, invalidated = 0, writes = 0, touched_images = 0, touched_buffers = 0,
	       clean_reads = 0, feedbacks = 0, buffer_ranges = 0, sets = 0, chain_reads = 0, waits = 0, cpu_copies = 0,
	       late_reads = 0, texel_syncs = 0, pending_buffers = 0, table_ranges = 0, pending_targets = 0, indexed_draws = 0,
	       scenes = 0, used_pairs = 0, left_clears = 0, journal_reads = 0, journal_words = 0, reloc_refs = 0, reloc_unrel = 0,
	       covered_waits = 0, read_values = 0, unvalued_reads = 0, srt_verify = 0,
	       copy_dispatches = 0, forwarded_reads = 0, forwarded_bytes = 0;
};

// spec_pending_buffers (under KYTY_SPECULATE=4 only): a table V#'s range with no
// buffer when the speculation translated its draw, left to its commit: the block carries the null buffer (size 0) until
// the commit obtains the range in order and writes the buffer's address and size at `offset` in `ring` (the
// speculation's table ring, fenced with its pending tick: not reused before then).
// spec_reloc_refs (live; -1, the default: on under KYTY_SPECULATE=4; with spec_pending_buffers): every table V# of a
// game buffer is such an entry too (`pending` false), with `since`, the registration epoch its address was proven at
// (held entries: their proof; a fresh lookup: the epoch read before it). Its range is not noted as a buffer range: at
// commit, an entry whose range had a buffer registered or unregistered over it since `since` (RegisteredSinceExact, the
// granule epochs only mode 4 keeps) is looked up again by the owner and its address written into the ring, instead of
// the segment stopping; one with none is left as it is.
struct PendingBuffer {
	uint64_t      address = 0, size = 0;
	StreamBuffer* ring    = nullptr;
	uint64_t      offset  = 0;
	bool          written = false, texel = false;
	bool          pending = true; // (no buffer when translated; else a found one, spec_reloc_refs)
	uint64_t      since   = 0;    // (spec_reloc_refs: its proof's registration epoch)
	// (The commit's, between its two steps: whether the range's game buffer was obtained.)
	bool          obtained = false;
};
inline thread_local bool t_pending_ok  = false; // (TableBlocks: a missing buffer may be left pending)
inline thread_local bool t_pending_hit = false; // (ObtainBufferSpec: it was)
inline thread_local bool t_no_range    = false; // (spec_reloc_refs: the V#'s lookups note no buffer range; the caller records it)
// (Mode 4, the GPU thread, Speculation::Before's proposed checks) The segment whose checks run (a worker entry parked on
// its table pipeline's compile writes only the cells of that segment on: those of segments before it went with their
// holes), and whether a check before the one running failed (the segment stops: nothing of the running one is done).
inline thread_local size_t t_check_segment = 0;
inline thread_local bool   t_checks_failed = false;
// Relocatable buffer references (KYTY_SPECULATE=4, the mode read as a translation begins: State::reloc_on): the table
// path's index-buffer bind and indirect draws a worker records as packets that carry the buffer handle and offset in a
// cell of their own (State::reloc_refs), which the commit rewrites with the range's live buffer when a registration
// joined or replaced it since (Speculation::RelocEligible / RelocPatch), where the segment stopped.
inline constexpr uint8_t RelocIndex = 1, RelocArgs = 2;
// (TableDraw's lookups of those two kinds, set only while relocation is on: ObtainBufferSpec notes the others.)
inline thread_local uint8_t t_reloc_scope = 0;
// A relocatable reference's cell: the handle (the vk::Buffer as its 64-bit value) and offset its packet's replay reads.
struct RelocCell {
	uint64_t buffer = 0, offset = 0;
};
// spec_nofault_journal: CopyGuest's reader while a no-fault read is served through the journal (the page's clean backing,
// never a fault; a failure refuses the read, not the speculation).
inline thread_local bool (*t_backing_copy)(void* out, uint64_t address, uint64_t bytes) = nullptr;

#if !defined(_WIN32)
// (Linux, WorkerCopy.) Whether [address, address + bytes) is in the backing view (a command buffer rebased through it,
// RebaseGuardedCommands): its protections never change, and its bytes are the guest's.
[[nodiscard]] inline bool InBackingView(uint64_t address, uint64_t bytes) {
	uint64_t base = 0, size = 0;
	return Libs::LibKernel::Memory::BackingView(&base, &size) && address >= base && address - base < size &&
	       bytes <= size - (address - base);
}

// (Linux.) How many bytes of [from, from + bytes), from its start, a speculation's or the state pass's thread reads:
// up to the first page a read watcher guards (Memory::ReadFaults), whose bytes a plain load would fault on and fetch
// from the GPU thread; all of a range in the backing view. Asked, never probed: no system call.
[[nodiscard]] inline uint64_t WorkerReadable(const void* from, uint64_t bytes) {
	const auto address = reinterpret_cast<uint64_t>(from);
	if (bytes == 0 || InBackingView(address, bytes) || !Libs::LibKernel::Memory::ReadFaults(address, bytes)) return bytes;
	const uint64_t end = address + bytes;
	uint64_t       at  = address;
	while (at < end) {
		const uint64_t next = std::min(end, (at | uint64_t {4095}) + 1);
		if (Libs::LibKernel::Memory::ReadFaults(at, next - at)) break;
		at = next;
	}
	return at - address;
}

// (Linux, ProcessPm4Spec's head probe.) Whether a page of [from, from + bytes) is one a guest write of the GPU thread
// guards (KYTY_WRITE_GUARD: no access until its lift, WriteGuard::Arm), exactly: the count and the counting filter first,
// without the lock (never a false "no"), g_lock shared only on a maybe. A plain load there faults into WriteGuard::OnFault
// and waits for the lift; Windows' probe, a GuardedCopy, stops on such a page. (A backing view's range is never guarded.)
[[nodiscard]] inline bool WriteGuarded(const void* from, uint64_t bytes) {
	const auto address = reinterpret_cast<uint64_t>(from);
	if (bytes == 0 || WriteGuard::g_count.load(std::memory_order_acquire) == 0 || !WriteGuard::MayBeGuarded(address, bytes))
		return false;
	std::shared_lock lock(WriteGuard::g_lock);
	return WriteGuard::AnyIn(address, bytes);
}
#endif

// Guest words a speculation's or the state pass's thread copies before it reads them (ProcessPm4Spec's command-word
// copies, the early register-table copy, SpecWorkerRead's labels), never by a fault, which would wait for the GPU thread
// (spec_thread_gpu_faults). As Common::GuardedCopy: the bytes not copied returned (0: all), a copy stopping at the first
// page it cannot read. `from` is the pointer the caller reads through (a guest address, or a rebased command buffer's
// backing view). `guarded` (the sites that read a guarded page through the backing view before): a range a guest write
// of the GPU thread guards, through the backing view first (WriteGuard::GuardedBacking, KYTY_WRITE_GUARD_SPEC).
// Windows: then Common::GuardedCopy, as before (rep movsb; the exception filter resumes a copy that faults on a page
// without access, a read watcher's or a read guard's). Linux: Common::GuardedCopy is a pread of /proc/self/mem there, a
// system call each, and it reads a page mprotect read-protected: GPU-written bytes not downloaded yet, stale, where a
// plain load would fault and fetch them. So there, as CopyGuest and GuardTable read (8f3a878f, be9b2f04): no page a
// read watcher guards is read (the copy stops before the first, WorkerReadable), whatever spec_backing_reads says; the
// rest through the backing view (live spec_backing_reads 1, the default; 0: a GuardedCopy of it, as his 0 does); a
// range in the backing view copied as it is.
[[nodiscard]] inline uint64_t WorkerCopy(void* out, const void* from, uint64_t bytes, bool guarded) {
	if (bytes == 0) return 0;
	const auto address = reinterpret_cast<uint64_t>(from);
	if (guarded)
		if (const auto* backing = WriteGuard::GuardedBacking(address, bytes)) {
			std::memcpy(out, backing, bytes);
			return 0;
		}
#if !defined(_WIN32)
	if (InBackingView(address, bytes)) {
		std::memcpy(out, from, bytes);
		return 0;
	}
	const uint64_t readable = WorkerReadable(from, bytes);
	if (readable == 0) return bytes;
	static auto& backing_reads = LiveSwitch::Find("spec_backing_reads", 1);
	if (backing_reads.load(std::memory_order_relaxed) != 0 &&
	    Libs::LibKernel::Memory::TryReadBackingToHost(address, out, readable))
		return bytes - readable;
	return bytes - readable + Common::GuardedCopy(out, from, readable);
#else
	return Common::GuardedCopy(out, from, bytes);
#endif
}

// A claimed packet can supply a recycled address. Use the guarded copy even for a rebased Windows view.
[[nodiscard]] inline uint64_t ClaimedWorkerCopy(void* out, uint64_t address, uint64_t bytes) {
	if (!GuestRange{address, bytes}.Valid()) return bytes;
	const auto* backing = WriteGuard::GuardedBacking(address, bytes);
	return WorkerCopy(out, backing != nullptr ? backing : reinterpret_cast<const void*>(address), bytes, false);
}

inline constexpr size_t CommitImageScratchCapacity = 1024;
// Mode 4 storage for one result's pending-use notes and one segment's staged slots.
inline constexpr size_t RestoreGeneralScratchBytes = 64 * 1024;

// spec_commit_targets (under KYTY_SPECULATE=4 only): a target left to its commit's
// acquisition (Speculation::Before).
struct PendingTarget {
	Common::SlotId id;
	Image*         image  = nullptr;
	uint64_t       serial = 0;
	uint32_t       base_level = 0, level_count = 1, base_layer = 0, layer_count = 1;
	bool           clear = false;
	// spec_depth_layers2: a layered depth target's draw, one entry per draw in record order (depth_desc: the
	// TextureCache::ImageDesc the normal path acquires it with, the draw state's). The worker recorded the draw loading; the
	// commit acquires the target as FindDepthTarget does, decides the load as AcquireRenderTargets does
	// (htile_load_decision) and, when that is a clear, records it itself: an empty rendering of the draw's view over the
	// draw's area, its depth load op CLEAR with the decided value (`width`, `height`, `layers`: the draw state's rendering;
	// `db_depth_clear`: DB_DEPTH_CLEAR at the draw, the value when the HTile fill does not give one).
	std::shared_ptr<void> depth_desc;
	bool                  depth_layers2 = false;
	uint32_t              layers2_width = 0, layers2_height = 0, layers2_layers = 0;
	float                 layers2_db_depth_clear = 0.0f;
};
// spec_depth_layers2 (under KYTY_SPECULATE=4 only): a layered
// depth target (no stencil) whose draw a speculation would refuse ('table: target download', 'table: cleared target') is
// left to the commit, one entry per draw: the commit makes the normal path's own calls (FindDepthTarget, IsMetaCleared,
// the load rule, TouchMeta) in record order and performs the draw's load-op clear itself, or stops the segment before
// acting on that entry (Speculation::Before).
[[nodiscard]] inline bool DepthLayers2On() {
	return kyty_local_speculate_mode.load(std::memory_order_relaxed) == 4;
}
// spec_depth_layers2: the layouts a depth target's own draws leave its layers in.
[[nodiscard]] inline bool DepthAttachmentLayout(vk::ImageLayout layout) noexcept {
	return layout == vk::ImageLayout::eDepthAttachmentOptimal || layout == vk::ImageLayout::eDepthStencilAttachmentOptimal ||
	       layout == vk::ImageLayout::eAttachmentFeedbackLoopOptimalEXT;
}
// spec_depth_layers2: a segment moved one of an image's states, from where it found it, to a layout that is not a depth
// attachment's: it used the image otherwise (sampled, storage, a copy, General). (A layer it did not move is not seen: a
// use in the layout it was found in needs no transition; such a use of a layer the commit clears is what the worker's
// check before the entry and the commit's after it cannot see.)
[[nodiscard]] inline bool UsedOtherwise(const VulkanImageState& found, const std::vector<VulkanImageState>& found_sub,
                                        const VulkanImageState& now, const std::vector<VulkanImageState>& now_sub) noexcept {
	const auto other = [](const VulkanImageState& was, const VulkanImageState& is) {
		return (is.layout != was.layout || is.access_mask != was.access_mask) && !DepthAttachmentLayout(is.layout);
	};
	const size_t n = std::max(found_sub.size(), now_sub.size());
	if (n == 0) return other(found, now);
	for (size_t i = 0; i < n; ++i)
		if (other(i < found_sub.size() ? found_sub[i] : found, i < now_sub.size() ? now_sub[i] : now)) return true;
	return false;
}
// (These three: on under KYTY_SPECULATE=4 and off in modes 1-3, read with the mode at each use.)
[[nodiscard]] inline bool ModeFour() {
	return kyty_local_speculate_mode.load(std::memory_order_relaxed) == 4;
}
[[nodiscard]] inline bool CommitTargetsOn() {
	return ModeFour();
}
[[nodiscard]] inline bool NoFaultJournalOn() {
	return ModeFour();
}
[[nodiscard]] inline bool PendingBuffersOn() {
	return ModeFour();
}
// (spec_reloc_refs re-proves a V# entry by the granule epochs, which only mode 4 keeps: outside it the switch is ignored
// whatever its value, so a forced 1 cannot leave a moved entry unpatched; said once.)
[[nodiscard]] inline bool RelocRefsOn() {
	static auto&       on   = LiveSwitch::Find("spec_reloc_refs", -1);
	static std::atomic said {false};
	const auto         v    = on.load(std::memory_order_relaxed);
	const bool         mode4 = kyty_local_speculate_mode.load(std::memory_order_relaxed) == 4;
	if (v > 0 && !mode4 && !said.exchange(true, std::memory_order_relaxed))
		std::printf("Speculation: spec_reloc_refs=1 ignored outside KYTY_SPECULATE=4 (no granule epochs there)\n");
	return v != 0 && mode4 && PendingBuffersOn();
}
// redo_level_precise (under KYTY_SPECULATE=4 only, the mode read at each use; exact): a used image's unmap stops a
// commit only over the bytes of the levels the segment sampled (ImageUse::sample_lo / sample_hi), when every access the
// segment made to it was a sampled view with a base level above 0 (Speculation::SampledLevelsMapped).
[[nodiscard]] inline bool RedoLevelPreciseOn() {
	return kyty_local_speculate_mode.load(std::memory_order_relaxed) == 4;
}

// A late read (State::late_reads): the range, and the effects log's end before it was read.
struct LateRead {
	uint64_t begin = 0, end = 0, since = 0;
};

// KYTY_SPEC_LATE_READS (live spec_late_reads, on by default under KYTY_SPECULATE=4): State::late_reads.
inline bool LateReads() {
	static auto& on = LiveSwitch::Find("spec_late_reads", [] {
		const char* value = std::getenv("KYTY_SPEC_LATE_READS");
		return value != nullptr ? std::atoll(value) : ModeToggle::Default("spec_late_reads");
	}());
	return on.load(std::memory_order_relaxed) != 0;
}
// KYTY_SPEC_READ_ONE_SET (live spec_read_one_set, on by default under KYTY_SPECULATE=4): State::pending_set, taken
// when a speculation begins (Inherit) or its state is cleared.
inline bool ReadOneSetOn() {
	static auto& on = LiveSwitch::Find("spec_read_one_set", ModeToggle::Default("spec_read_one_set"));
	return on.load(std::memory_order_relaxed) != 0;
}
// (KYTY_SPECULATE=4, State::before_merge: a noted range's key, by list, for the open segment's ranges noted once.)
struct NoteSeenKey {
	uint64_t begin = 0, end = 0;
	uint32_t list  = 0;
	bool     operator==(const NoteSeenKey&) const = default;
};
struct NoteSeenHash {
	size_t operator()(const NoteSeenKey& key) const noexcept {
		uint64_t h = key.begin * 0x9E3779B97F4A7C15ull;
		h ^= (key.end + 0x632BE59BD9B4E019ull) + (h << 6u) + (h >> 2u);
		h ^= key.list * 0xD6E8FEB86659FD93ull;
		return static_cast<size_t>(h ^ (h >> 31u));
	}
};
// spec_inherit_lazy (under KYTY_SPECULATE=4 only, the mode read at each Inherit): State::Inherit
// takes the chain's union from the state before it (its own chain union and its own sets) when the chain beyond that state
// is still the one it inherited, in place of merging every state of the chain (~20 at a spike: ~0.6 us a worker table
// draw).
inline bool InheritLazyOn() {
	return kyty_local_speculate_mode.load(std::memory_order_relaxed) == 4;
}
// Live owner_index (KYTY_OWNER_INDEX; -1, the default: on under KYTY_SPECULATE=4; 1 on, 0 off): State::Inherit also
// builds the chain's owners by range (for each range a state of the chain journals or writes, the nearest such state), so
// ReadWord and ReadCopyRun find the state their walk would stop at with one search and a check of the links to it, in
// place of two RangeSet searches a state walked (~49 chain steps a draw at a spike). Read at Inherit: a flip takes effect
// at the next speculation.
inline bool OwnerIndexOn() {
	static auto& on = LiveSwitch::Find("owner_index", -1);
	const auto   v  = on.load(std::memory_order_relaxed);
	return v > 0 || (v < 0 && kyty_local_speculate_mode.load(std::memory_order_relaxed) == 4);
}
// KYTY_SPEC_READ_ONE_SET_VERIFY (live spec_read_one_set_verify N, default 0): every Nth read pending_set clears also put
// through the four searches, a disagreement counted (spec_one_set_mismatch; State::VerifyOneSet).
inline int64_t ReadOneSetVerifyEvery() {
	static auto& every = LiveSwitch::Find("spec_read_one_set_verify", 0);
	return every.load(std::memory_order_relaxed);
}
// KYTY_SPEC_WALK_FROM_STAMP (live spec_walk_from_stamp, on by default): the clean-read check's log walk tries first
// the entry the read's latest stamp names (EffectsLog::WriteOverFromStamp), the walk from the speculation's start after.
inline bool WalkFromStampOn() {
	static auto& on = LiveSwitch::Find("spec_walk_from_stamp", 1);
	return on.load(std::memory_order_relaxed) != 0;
}
// KYTY_SPEC_COMMIT_VERIFY (live spec_commit_verify N, default 0): every Nth stamp-led walk checked by the walk from the
// speculation's start as well (spec_commit_verified / spec_commit_mismatch).
inline int64_t CommitVerifyEvery() {
	static auto& every = LiveSwitch::Find("spec_commit_verify", 0);
	return every.load(std::memory_order_relaxed);
}

// KYTY_SPEC_COMPLETED_SNAPSHOT (live spec_completed_snapshot; on under KYTY_SPECULATE=4, off in mode 0): a completion
// (ProposedSet::complete) keeps a snapshot of each image it completed (ProposedSet::Completed::state, subresources), and
// Before's K1 test keeps the state of a no-barrier use of a completed-now image while its state equals that snapshot,
// part-transited too (Speculation::Before). Off: only while whole in the completion's layout with shader read, as before.
[[nodiscard]] inline bool CompletedSnapshotOn() {
	static auto& on = LiveSwitch::Find("spec_completed_snapshot", ModeToggle::Default("spec_completed_snapshot"));
	return on.load(std::memory_order_relaxed) != 0;
}

// KYTY_SPEC_SET_CPU_DIRTY_STOP (live spec_set_cpu_dirty_stop; -1, the default: on under KYTY_SPECULATE=4; 1 on, 0 off):
// a commit stops at an image the CPU wrote since its segment found it (Speculation::CommitSegments), the entry of a set's
// image made before its refresh test (TableTransit, TableValidateSet). Off: neither, as before.
[[nodiscard]] inline bool SetCpuDirtyStopOn() {
	static auto& stop  = LiveSwitch::Find("spec_set_cpu_dirty_stop", -1);
	const auto   value = stop.load(std::memory_order_relaxed);
	return value > 0 || (value < 0 && kyty_local_speculate_mode.load(std::memory_order_relaxed) == 4);
}
// Changed's stamps (KYTY_SPECULATE=4 only): Speculation::Changed()'s per-item tests answered from stamps, each only where
// the per-item test would answer "unchanged" too (every refusal kept): an image's StillResolvedExact from its overlap
// epoch (Image::overlap_epoch, kept by TextureCache::StampRegistrationPages); the unmap tests of the segment's buffer
// ranges, table ranges, clean and late reads skipped when the merged unmap list says no unmap since meets their one hull
// (made in Changed, on the GPU thread, only when an unmap moved the mapping epoch); the call after Before checks from the
// epochs read just before the first call, when that passed. (A range answered by its live buffer is not one of them: it
// passes ranges the region and granule tests refuse.) Other modes: none of it, the overlap stamps not kept either.
[[nodiscard]] inline bool ChangedStampsOn() {
	return kyty_local_speculate_mode.load(std::memory_order_relaxed) == 4;
}
// KYTY_SPEC_COPY_IMAGE_REFUSE (live spec_copy_image_refuse; the same rule): a speculation's copy (journaled or on the GPU)
// or GPU fill over image memory is refused (BufferCache::CopyBuffer, FillBuffer: a hole when its packet is a dispatch's
// linear copy; at a DMA_DATA or COPY_DATA packet, which is no hole, the speculation ends), and so is a worker binding an
// image its open segment writes (TextureCache's read-only lookups, TableTransit, NativeXprEmitTargets). Off: none of it,
// as before.
[[nodiscard]] inline bool CopyImageRefuseOn() {
	static auto& refuse = LiveSwitch::Find("spec_copy_image_refuse", -1);
	const auto   value  = refuse.load(std::memory_order_relaxed);
	return value > 0 || (value < 0 && kyty_local_speculate_mode.load(std::memory_order_relaxed) == 4);
}

// Per-image worker requests, including transits that emit no barrier.
enum GeneralReadUse : uint8_t {
	GeneralRead = 1,
	GeneralOther = 2,
	GeneralAttachment = 4,
	GeneralStorage = 8,
	GeneralPartial = 16,
	SroRead = 32,
};
struct PendingImagePlan;

// An image's barrier state as a segment found it (the commit transitions the image there first if other work moved
// it since) and as it left it.
struct ImageUse {
	Image*                        image  = nullptr;
	uint64_t                      serial = 0;
	VulkanImageState              found, left;
	std::vector<VulkanImageState> found_subresources, left_subresources;
	uint64_t                      found_group = 0, left_group = 0; // Image::transit_group
	bool                          found_buffer_modified = false; // (Image::IsBufferModified when the segment found it)
	// The levels its sampled views spanned, [sample_lo, sample_hi), and whether any access was not one (redo_level_precise).
	uint32_t                      sample_lo = UINT32_MAX, sample_hi = 0;
	bool                          sample_other = false;
	bool                          found_cpu_dirty = false; // (Image::IsCpuDirty, maybe-dirty too, when the segment found it)
	uint64_t                      found_validity  = 0;     // (Image::validity then, read before it)
	bool                          found_stencil_modified = false; // (Image::IsStencilModified then: spec_copy_image_refuse)
	// The write accesses among the segment's accesses to it (Image::GetBarriers, every transition): WriteTarget a colour
	// or depth / stencil attachment write, WriteStorage a shader (storage) write, WriteOther any other write (a transfer:
	// a copy, a clear, an upload; a host or memory write). Its commit's pending-slot test reads them.
	static constexpr uint8_t      WriteTarget = 1, WriteStorage = 2, WriteOther = 4;
	uint8_t                       writes = 0;
	// Its segment's Before left the image's state as it was (no restore), and After leaves it too (no left state
	// written): a use with no barrier recorded, found wholly Undefined (Speculation::Before's restore loop).
	bool                          keep_state = false;
	// Any access of the segment's not a shader read in the shader-read-only layout (Image::GetBarriers): an image a set of
	// the segment completed in its Before is restored only when the replay keeps it in that layout.
	bool                          not_sampled = false;
	// GPU work wrote it through a buffer since the segment found it: its commit's Before refreshes it as the normal path's
	// binding does (Speculation::Before, mode 4).
	bool                          refresh = false;
	// (spec_pool_layers) The layers its accesses spanned, [layer_lo, layer_hi), and whether any access named no range
	// (ImageEntry's, from Image::GetBarriers); layer_nontarget: the first access not as a depth attachment, by kind
	// (LayerNontarget; 0: none): a binding the normal path refreshes through FindTexture / RefreshImage.
	uint32_t                      layer_lo = UINT32_MAX, layer_hi = 0;
	bool                          layer_other = false;
	uint8_t                       layer_nontarget = 0;
	uint8_t                       general_read_use = 0;
	uint64_t                      first_general_to_sro = 0;
	bool                          restore_general = false; // approved in Before, issued at splice
	// (spec_pool_layers' refusal counters: this use counted already, at most once per use whatever the calls.)
	mutable bool                  pool_counted = false;
	enum LayerNontarget : uint8_t {
		NontargetSampled = 1, // a shader read (sampled) access
		NontargetStorage,     // a shader write or storage access
		NontargetTransfer,    // a transfer access or layout
		NontargetGeneral,     // the General layout
		NontargetFolded,      // a depth attachment access with a shader read folded in
		NontargetOther,       // any other (a non-depth layout, no access)
	};
};

// The 64 KiB granules ranges were added over, hashed into 4096 bits, and up to BigRanges ranges over 64 granules or
// more as they are (more: all): one look before a range set's search, for reads mostly of memory nothing pending
// writes. (With every range of 4 MiB or more taken as all, 88% of a speculation thread's ~125K reads a frame went on to
// four range set searches: about a quarter of its translation, 10-31.)
struct GranuleFilter {
	static constexpr size_t  BigRanges = 8;
	std::array<uint64_t, 64> bits {};
	bool                     all = false;
	uint32_t                 big_count = 0;
	std::array<std::pair<uint64_t, uint64_t>, BigRanges> big {}; // [begin, end)
	[[nodiscard]] static uint32_t Bit(uint64_t granule) noexcept {
		return static_cast<uint32_t>((granule * 0x9E3779B97F4A7C15ull) >> 52u);
	}
	void AddBig(uint64_t begin, uint64_t end) noexcept {
		// (KYTY_SPECULATE_BIG_FILTER, live speculate_big_filter: 0 takes any as all, as before.)
		static auto& kept = LiveSwitch::Find("speculate_big_filter", 1);
		if (kept.load(std::memory_order_relaxed) == 0) {
			all = true;
			return;
		}
		for (uint32_t i = 0; i < big_count; ++i)
			if (big[i].first <= end && begin <= big[i].second) { // (overlapping or touching: one range)
				big[i] = {std::min(big[i].first, begin), std::max(big[i].second, end)};
				return;
			}
		if (big_count == BigRanges) {
			all = true;
			return;
		}
		big[big_count++] = {begin, end};
	}
	void Add(uint64_t address, uint64_t size) noexcept {
		if (size == 0) return;
		const auto first = address >> 16u, last = (address + size - 1) >> 16u;
		if (last - first >= 64) return AddBig(address, address + size);
		for (auto granule = first; granule <= last; ++granule) bits[Bit(granule) >> 6u] |= uint64_t {1} << (Bit(granule) & 63u);
	}
	[[nodiscard]] bool MayHold(uint64_t address, uint64_t size) const noexcept {
		if (all) return true;
		if (size == 0) return false;
		for (uint32_t i = 0; i < big_count; ++i)
			if (big[i].first < address + size && address < big[i].second) return true;
		const auto first = address >> 16u, last = (address + size - 1) >> 16u;
		if (last - first >= 64) return true;
		for (auto granule = first; granule <= last; ++granule)
			if (((bits[Bit(granule) >> 6u] >> (Bit(granule) & 63u)) & 1u) != 0) return true;
		return false;
	}
	void Merge(const GranuleFilter& other) noexcept {
		all = all || other.all;
		for (size_t i = 0; i < bits.size(); ++i) bits[i] |= other.bits[i];
		for (uint32_t i = 0; i < other.big_count && !all; ++i) AddBig(other.big[i].first, other.big[i].second);
	}
	void Clear() noexcept {
		bits.fill(0);
		all       = false;
		big_count = 0;
	}
};

struct Segment {
	Counts                end;
	bool                  bda_all = false; // all BDA ranges prepared before it (an unbounded plan)
	std::vector<ImageUse> images;
	size_t                recorded = 0; // the recorder's recorded command buffers up to this count
	// A worker summarizes pending buffer entries when it closes a segment. The commit uses the summary in
	// Speculation::Before and the patch step. A valid summary records whether any entry still needs a buffer,
	// the oldest proof epoch, and the span of the entries' ranges.
	struct PendingSummary {
		bool     valid = false, any_pending = false;
		uint64_t min_since = UINT64_MAX, begin = UINT64_MAX, end = 0;
	} pending_summary;
	// Sealed from worker-private notes in mode 4.
	// Only the proposal range and its completion budget can move at commit.
	struct CommitImageIndex {
		std::vector<std::pair<const Image*, size_t>> uses;
		std::vector<uint64_t>                         bound_sets;
		size_t                                       proposal_first = SIZE_MAX, proposal_end = 0;
		size_t                                       completion_first = 0, completion_end = 0; // pending-slot prefix counts

		[[nodiscard]] size_t FindUse(const Image* image, size_t missing) const {
			const auto it = std::ranges::lower_bound(uses, image, std::less<const Image*> {},
			                                         [](const auto& use) { return use.first; });
			return it != uses.end() && it->first == image ? it->second : missing;
		}
	} commit_image_index;
	size_t pending_set_uses_end = 0;
	bool pending_set_use_overflow = false;
	uint32_t restore_general_count = 0; // (Before approved these images, counted once the packets splice)
};

// KYTY_SPEC_DRAW_INDIRECT_VERIFY (live spec_draw_indirect_verify, N: every Nth DRAW_INDIRECT taken as a table draw, 0
// off): what such a draw was translated from and emitted, checked on the GPU thread where its arguments are current
// (Libs::Graphics::VerifyDrawIndirect: at once on the GPU thread, after the segment's Before() at a commit).
struct DrawIndirectVerify {
	uint64_t                packet = 0;   // the packet as translated (its guest address, or a backing view of it)
	std::array<uint32_t, 5> words {};     // its dwords then
	bool                    guarded_packet = false;
	uint64_t                base = 0, args = 0; // the arguments' base register then, and the address drawn from
	uint32_t                primitive = 0;
	const void*             buffer = nullptr; // the buffer the drawIndirect reads (its identity only: never dereferenced)
	uint64_t                offset = 0;
	uint32_t                stride = 0, count = 0;
	bool                    copy   = false; // drawn from a copy of the bytes in a host-visible ring, `copied` its bytes
	std::array<uint32_t, 4> copied {};
	bool                    read   = false; // `taken`: the guest bytes of the arguments when translated
	std::array<uint32_t, 4> taken {};
	size_t                  segment = 0;    // (a speculation's: the segment it is in)
};

// An image's barrier state as the speculation's work leaves it so far (Image::GetBarriers uses it), and as the open
// segment found it (`used`: the open segment transitioned it).
struct ImageEntry {
	Image*                        image  = nullptr;
	uint64_t                      serial = 0;
	VulkanImageState              state;
	std::vector<VulkanImageState> subresources;
	uint64_t                      group = 0;
	bool                          used  = false;
	VulkanImageState              found;
	std::vector<VulkanImageState> found_subresources;
	uint64_t                      found_group = 0;
	bool                          found_buffer_modified = false;
	// (redo_level_precise) The open segment's accesses to it, every transition (Image::GetBarriers): the levels of those
	// that were a sampled view with a base level above 0 (shader-read-only layout, shader-read access, a level range),
	// [sample_lo, sample_hi); sample_other: any other (a whole-image range, base level 0, a target, storage, General,
	// a transfer, a clear, an upload, a download).
	uint32_t                      sample_lo = UINT32_MAX, sample_hi = 0;
	bool                          sample_other = false;
	bool                          found_cpu_dirty = false; // (spec_set_cpu_dirty_stop)
	uint64_t                      found_validity  = 0;
	bool                          found_stencil_modified = false; // (spec_copy_image_refuse)
	uint8_t                       writes = 0; // (the open segment's write accesses: ImageUse::writes)
	bool                          not_sampled = false; // (ImageUse::not_sampled)
	// (spec_pool_layers) The open segment's accesses' layer span, [layer_lo, layer_hi); layer_other: one with no range (the
	// whole image). Recorded whatever the switch, as sample_lo / sample_hi.)
	uint32_t                      layer_lo = UINT32_MAX, layer_hi = 0;
	bool                          layer_other = false;
	uint8_t                       layer_nontarget = 0; // (ImageUse::layer_nontarget: the first such access's kind)
	uint8_t                       general_read_use = 0;
	uint64_t                      first_general_to_sro = 0;
	uint64_t*                     restore_general_order = nullptr; // the owning translation's open segment
};

// (spec_predict_dcc=3.) The fast clears speculations' holes will consume, by surface and slice, until that speculation
// finishes: speculations in flight each found a target's clear not consumed (the cache's mask, a predicted fill, a
// chained speculation's fact) and each made its first draw on it a hole, but only the first to commit consumed it
// (the view save, 9 Nov: ~48 speculations a report holed on one surface; 82-91 % of those holes cleared nothing).
inline std::mutex& ConsumePendingLock() {
	static std::mutex lock;
	return lock;
}
inline std::unordered_map<uint64_t, uint32_t>& ConsumePendingMap() {
	static std::unordered_map<uint64_t, uint32_t> map;
	return map;
}
[[nodiscard]] inline uint64_t ConsumeKey(uint64_t address, uint32_t slice) noexcept {
	return (address << 6u) ^ (slice & 63u);
}
inline void ConsumePendingAdd(uint64_t key, bool add) {
	std::lock_guard lock(ConsumePendingLock());
	auto& map = ConsumePendingMap();
	if (add) {
		++map[key];
	} else if (const auto found = map.find(key); found != map.end() && --found->second == 0) {
		map.erase(found);
	}
}
// spec_predict_dcc (mode 4: 3): 3 reads a surface another speculation's hole will consume the clear of as not cleared.
[[nodiscard]] inline bool ConsumePendingOn() {
	static auto& predict = LiveSwitch::Find("spec_predict_dcc", ModeToggle::Default("spec_predict_dcc"));
	return predict.load(std::memory_order_relaxed) == 3;
}

struct State {
	// What the work needs, in order, for all segments (Segment::end splits them):
	// - ranges it reads, made current before it (buffer uploads); ranges it writes (obtained written before it:
	//   their CPU-dirty pages uploaded, then GPU-owned);
	// - BDA read ranges (GpuResourceManager::PrepareBdaReadRanges) before it;
	// - TextureCache::InvalidateMemoryFromGPU calls (formatted buffers the work writes), before it;
	// - guest memory writes (labels, linear copies made on the CPU) and copy feedback snapshots of what its linear copies
	//   made on the GPU (BufferCache::ScheduleCopyFeedback), after it;
	// - the images and buffers it uses, touched in the caches' LRU after it (an image only a speculation uses must
	//   not age out under it);
	// - guest memory it read on the CPU as no GPU work had written it: a hole that writes it there since stops the
	//   commit before the segment.
	std::vector<Range>                       current, written, invalidated, clean_reads, feedbacks;
	// - the ranges of the game buffers it uses on the GPU (their buffers registered over them still: none registered
	//   or unregistered in their tracker regions since it began);
	std::vector<Range> buffer_ranges;
	// - under KYTY_SPECULATE=4 (reloc_on, read as the translation begins: a live mode change cannot split a segment's
	//   notes): its relocatable buffer references (the table path's index buffer and draw arguments), each a cell in its
	//   packet's copy in the passive producer's chunk, valid until the segment's splice or discard (the commit writes it
	//   before the splice: RelocPatch; RelocCellsRelease lets go of it after), and the ranges of the other buffer
	//   references its lookups gave the work, which it records plainly (merged as buffer_ranges are: a union moved when a
	//   part of it did). A segment holding any a registration moved over is not relocated.
	struct RelocRef {
		uint64_t   begin = 0, end = 0;
		uint8_t    kind  = 0;       // RelocIndex / RelocArgs
		RelocCell* cell  = nullptr;
	};
	std::vector<RelocRef> reloc_refs;
	std::vector<Range>    reloc_unrel;
	bool                  reloc_on = false;
	void NoteUnrel(uint64_t address, uint64_t size) {
		if (reloc_on) (void)Note(reloc_unrel, Sealed().reloc_unrel, address, size);
	}
	// - the descriptor sets it binds (a hole that retires one stops the commit before it: it may be reused under it);
	std::vector<uint64_t> sets;
	struct PendingSetUse {
		uint64_t set;
		uint64_t order;
	};
	std::unique_ptr<PendingSetUse[]> pending_set_uses;
	size_t pending_set_use_count = 0;
	bool pending_set_use_overflow = false;
	uint64_t image_access_order = 0; // orders barriers and pending set uses in the open segment
	// - words it read from a previous speculation's pending writes, and the waits it found satisfied (ChainRead);
	std::vector<ChainRead> chain_reads;
	std::vector<WaitCheck> waits;
	// - under KYTY_SPECULATE=4 (journal_reads_on, as the state is made or cleared): the words it read from its own
	//   pending writes (JournalRead) and the words it took, which its commit checks against memory
	//   (Speculation::JournalReadsMoved);
	std::vector<JournalRead> journal_reads;
	std::vector<uint32_t>    journal_words;
	bool                     journal_reads_on = kyty_local_speculate_mode.load(std::memory_order_relaxed) == 4;
	// - under KYTY_SPECULATE=4 (read_values_on, as the state is made or cleared): the bytes of its small clean reads made
	//   through ReadJournaled (ReadValue), and the clean reads it made any other way (command words, the buffer cache's
	//   reads, the kernel's plain one, the table path's, a copy's source read through its destination, and those over
	//   ReadValue::MaxBytes), which keep no bytes: a range one of those touched is never passed by value at the commit
	//   (Speculation::ReadValuesHold).
	std::vector<ReadValue> read_values;
	Speculation* forward_owner = nullptr;
	// A state-pass cut has at most 128 draw/dispatch packets. Oversized records conservatively block forwarding.
	static constexpr size_t CopyDispatchLimit = 128;
	std::vector<CopyDispatch> copy_dispatches;
	bool copy_dispatch_overflow = false;
	void NoteCopyDispatch(const CopyDispatch& dispatch) {
		if (copy_dispatches.size() == CopyDispatchLimit) {
			copy_dispatch_overflow = true;
			return;
		}
		if (copy_dispatches.capacity() == 0) copy_dispatches.reserve(CopyDispatchLimit);
		copy_dispatches.push_back(dispatch);
	}
	std::vector<ForwardedRead> forwarded_reads;
	std::vector<uint8_t> forwarded_bytes;
	// Resolver scratch, empty between reads. Its capacity is reused by this translation state.
	struct ForwardPiece {
		uint64_t destination, source, bytes;
		decltype(ForwardedRead::writers) writers;
	};
	std::vector<ForwardPiece> forward_pieces;
	[[nodiscard]] bool ForwardReadsEnabled() const {
		return forward_owner != nullptr;
	}
	[[nodiscard]] bool MightReadForwarded(uint64_t address, uint64_t size);
	[[nodiscard]] bool ReadForwarded(uint64_t address, void* out, uint64_t size);
	std::vector<Range>     unvalued_reads;
	bool                   read_values_on = kyty_local_speculate_mode.load(std::memory_order_relaxed) == 4;
	// - the sources and destinations of the copies it makes on the CPU at its commit (in order: what the guest or the
	//   processor writes there before is copied, or copied over): no GPU work may have written them since.
	std::vector<Range> cpu_copies;
	// - guest memory it read on the CPU where its chain had a pending write when it began, whose speculation or record
	//   was unlinked since (made, so in memory: KYTY_SPEC_LATE_READS), with the effects log's end before the read: only
	//   the processor's writes logged after that, or GPU work's since it began, stop the commit. (As a clean read, the
	//   write it read, logged after the speculation began, stopped it: the graphics queue's linear copy to its
	//   constants in the submission before, unlinked by its Done while a chunk of the next one translated, a correct
	//   read stopping the rest of the chunk, ~0.35 ms a frame of in-order translation at the arch, 1 Nov.)
	// - the texel buffer ranges it reads over images GPU work wrote that its own work does not use (KYTY_SPECULATE_TEXEL_SYNC):
	//   the commit synchronizes them from the images before its work, as the normal path does at the draw
	//   (BufferCache::EnsureTexelContents).
	std::vector<Range> texel_syncs;
	std::vector<PendingBuffer> pending_buffers; // (spec_pending_buffers)
	std::vector<Range>         table_ranges;    // (their ranges, merged as notes are: the commit's host-write and unmap checks)
	std::vector<PendingTarget> pending_targets; // (spec_commit_targets)
	bool                       target_failed = false; // (spec_commit_targets: the commit's Before could not acquire one)
	const char*                target_failed_why = nullptr; // (its first site's stop reason: Speculation's TargetFailed)
	bool                       images_failed = false; // (spec_worker_images: a set's pending slot not completed)
	bool                       any_resolve   = false; // (mode 4: a proposed set has a resolve, Before's pass for it)
	bool                       any_general_restore = false;
	// (Mode 4) The raw SRT words a translation read from the stale clean backing where GPU work had written them into a
	// buffer (the in-order read is that buffer's readback), and the specialization words whose read failed as the in-order
	// one fails (`expect_fail`: GPU-written, no clean read on any thread; the lookup went on unspecialized): each checked at
	// its segment's commit (Speculation::SrtVerifyHolds); one that differs stops the segment (srt_failed).
	struct SrtVerifyRead {
		uint64_t address     = 0;
		uint32_t value       = 0;
		bool     expect_fail = false;
	};
	std::vector<SrtVerifyRead> srt_verify;
	bool                       srt_failed = false;
	std::vector<LateRead>        late_reads;
	const std::atomic<uint64_t>* log_end    = nullptr; // (the effects log's end: Speculation::m_log)
	bool                         late       = false;   // (ReadWord: the word it read was such a read; late_since before it)
	uint64_t                     late_since = 0;
	std::vector<GuestRange>                  bda;
	bool                                     bda_all = false; // the open segment's
	std::vector<MemoryWrite>                 writes;
	std::vector<std::pair<Image*, uint64_t>> touched_images; // and the serial
	// spec_worker_sets: the image sets this speculation built itself (RenderExecutor::TableResolveSet,
	// read only), by the catalog's pair and the words' hash; `segment`: the open segment then (or, when that one was
	// re-run as a hole, the segment after: Speculation::CommitSegments). Published into the
	// catalog when its segment commits. An unfinished proposal is discarded or kept aside until no draw can use it.
	struct ProposedSet {
		enum class Settlement { Discard, Publish, RetireRestored };
		const void*               pair = nullptr;
		uint64_t                  hash = 0;
		void*                     set  = nullptr;
		size_t                    segment = 0;
		bool                      settled = false;
		std::function<void(Settlement)> settle;
		std::function<bool(PendingImagePlan*)> complete; // (spec_worker_images: its pending slots, at its segment's commit)
		// (With `complete`, read only, at its segment's commit before it: whether `written` holds any of the memory its
		// completion uploads from: each pending slot's own desc range (data, metadata range, stencil plane) and every
		// image over the slot's bytes as FindImage would meet them (TextureCache::ImagesOverWritten).)
		std::function<bool(const std::function<bool(uint64_t, uint64_t)>&)> pending_written;
		// (With `complete`, spec_pool_layers, read only, the GPU thread: whether any pending slot's own data range meets
		// [address, address + size): the only images its completion's FindTexture can resolve to are over those bytes.)
		std::function<bool(uint64_t, uint64_t)> pending_over;
		// (The images `complete` made its pending slots', each as it was then (its serial), the set's descriptor set handle
		// as State::sets notes it and the layout it transited each to: its segment's Before restores them only as the
		// replay binds them; the commits of later segments that bind the set test them, spec_set_cpu_dirty_stop off.)
		struct Completed {
			const Image*    image  = nullptr;
			uint64_t        serial = 0;
			uint64_t        set    = 0;
			vk::ImageLayout layout = vk::ImageLayout::eUndefined;
			// (spec_completed_snapshot: the image's barrier state as `complete` left it, read under its StateLock once the
			// set's TableCompletePendingImages returned: the whole state and the per-subresource vector. Before's K1 keep
			// test compares the state then with it.)
			bool                          snapshot = false;
			VulkanImageState              state;
			std::vector<VulkanImageState> subresources;
		};
		std::vector<Completed> completed;
		bool restored_general = false; // its recorded pending uses were proved only in its completing segment
		std::function<bool()>     check; // (spec_proposed_check: still current at its segment's commit)
		std::function<void()>     on_hole; // (its segment re-run as a hole, the GPU thread: what must not move to the next one)
		// (Its commit's settle, Speculation::After: what must run at once, in order (settle_now: an entry's records, pipeline
		// and metadata notes; empty: nothing), the catalog's owner whose write the rest takes (RenderExecutor, opaque here;
		// null: settled at once, as before), and whether that rest must not wait past its commit (settle_must_now: it
		// retires a set; empty: it may wait).)
		std::function<void()>     settle_now;
		const void*               catalog_owner = nullptr;
		std::function<bool()>     settle_must_now;
		// (Mode 4, a worker's capture of colour targets no image existed for: what its commit makes once every check of the
		// segment passed, before the pending images are completed; false stops the segment. Empty: nothing. With it, read
		// whether a target meets [address, address + size) by its data, metadata range or stencil plane.
		// SegmentWritesRange checks only virtual targets. Restore-general also checks them after resolution.)
		std::function<bool()>                   resolve;
		std::function<bool(uint64_t, uint64_t, bool include_resolved)> resolve_over;
		size_t                                 pending_image_slots = 0; // at most one completed entry per pending slot
		uint64_t                               premut_deferred_set = 0; // exact descriptor handle, set at commit

		[[nodiscard]] Settlement CommitSettlement() const noexcept {
			return restored_general ? Settlement::RetireRestored : Settlement::Publish;
		}
	};
	std::vector<ProposedSet> proposed_sets;
	void SettleProposedSets(size_t committed_segment, bool all) {
		for (auto& p: proposed_sets)
			if (!p.settled && (all || p.segment <= committed_segment)) {
				p.settled = true;
				p.settle(all ? ProposedSet::Settlement::Discard : p.CommitSettlement());
			}
		if (all) proposed_sets.clear();
	}
	std::vector<Common::SlotId>              touched_buffers;
	// In mode 4 a direct-mapped filter skips repeated touches within the open segment. A hit is the same image
	// and serial or the same buffer slot. A miss records the touch for the commit's validation and LRU updates
	// (Speculation::Changed / After). Closing or rolling back a segment clears the filter so removed touches can
	// be recorded again.
	static constexpr size_t                                TouchSeenSlots = 64;
	std::array<std::pair<const void*, uint64_t>, TouchSeenSlots> touch_image_seen {};
	std::array<Common::SlotId, TouchSeenSlots>             touch_buffer_seen {};
	// Whether the open segment records this touch (false: a repeat, already recorded in it).
	[[nodiscard]] bool TouchImageOnce(const void* image, uint64_t serial) {
		auto& seen = touch_image_seen[((reinterpret_cast<uintptr_t>(image) >> 4u) ^ serial) % TouchSeenSlots];
		if (seen.first == image && seen.second == serial) return false;
		seen = {image, serial};
		return true;
	}
	[[nodiscard]] bool TouchBufferOnce(Common::SlotId buffer) {
		auto& seen = touch_buffer_seen[(buffer.index ^ (buffer.generation << 7u)) % TouchSeenSlots];
		if (seen && seen == buffer) return false;
		seen = buffer;
		return true;
	}
	void TouchSeenReset() {
		touch_image_seen.fill({nullptr, 0});
		touch_buffer_seen.fill(Common::SlotId {});
	}
	// All segments' current and written ranges and guest memory writes, for the caches' questions; the open
	// segment's guest memory writes (made after its work: its work cannot read them) and the sources of its copies
	// (read after its work: its work cannot write them).
	RangeSet current_set, written_set, journal_set, open_journal_set, open_copy_sources;
	std::vector<Segment>                     closed;
	// KYTY_SPEC_DRAW_INDIRECT_VERIFY: its sampled DRAW_INDIRECT table draws, by segment (DrawIndirectVerify::segment).
	std::vector<DrawIndirectVerify>          draw_verifies;
	std::vector<ImageEntry>                  overlay;
	std::unordered_map<const Image*, size_t> overlay_index;
	std::vector<size_t>                      used; // overlay entries the open segment transitioned
	// (Mode 4) moved by every overlay entry taken (Image::SpeculativeEntry: every transition, first touch, read of an
	// entry) and by every write the open segment notes (NoteWritten, Journal): a worker's table draw in place while
	// neither moved since its last one (TableDraw, TableXpr::spec_place). Never reset: they only grow.
	uint64_t overlay_gen = 0, open_gen = 0;
	// The upload rings its work reads (BufferCache::GetTableUploadBuffer, GetShaderUploadBuffer): its own, what they
	// fence gets the commit's tick.
	StreamBuffer* table_upload  = nullptr;
	StreamBuffer* shader_upload = nullptr;
	// Why the packet being translated cannot be (null: it can); whether the speculation stops there even when the
	// packet could be a hole (Stop).
	const char* refused = nullptr;
	bool        stop    = false;
	// (KYTY_FRAMEGEN) its first G-buffer draw was left to the GPU thread for the frame's camera (LeaveCameraDraw).
	bool camera_left = false;
	// The speculation of the command buffer before this one while it is not committed (run-ahead): its pending guest
	// memory writes, the ranges its work writes and the image states it leaves are this one's too (ReadJournaled,
	// JournalIntersects, WrittenIntersects, ChainImage). Null: none. What the speculations before it write, merged
	// (Inherit: one lookup, the chain walked when it hits).
	std::atomic<const State*> previous {nullptr}; // (unlinked by the thread that commits)
	// Set by the GPU thread when it would rather translate the rest itself (Speculation::CommitReady): the translation
	// stops at its next packet. Null: never.
	const std::atomic<bool>* cancel = nullptr;
	// (Mode 4) set when it sees `cancel` (ProcessPm4Spec's poll; Speculation::Translator::cancel_seen): the GPU thread's
	// spin goes on through the tail. Null: none.
	std::atomic<bool>* cancel_seen = nullptr;
	RangeSet                  chain_journal, chain_written;
	// (spec_inherit_lazy) The chain Inherit merged, from `previous` on, and whether Inherit ran since Clear: the next
	// state's Inherit takes this one's union when its chain beyond this one is still these, in order.
	std::vector<const State*> chain_members;
	bool                      chain_ready = false;
	// (owner_index) The chain's owners by range as Inherit found it: sorted, disjoint spans, each the depth in
	// chain_members (0: `previous`) of the nearest state whose journal_set or written_set covers it. Those sets no
	// longer change (see Inherit); a link that changed since is caught at the lookup (IndexedState). Ready: built.
	struct OwnerSpan {
		uint64_t begin = 0, end = 0;
		uint32_t depth = 0;
	};
	std::vector<OwnerSpan> owner_index;
	bool                   owner_index_ready = false;
	// The granules of journal_set, written_set, chain_journal and chain_written (a look before their searches).
	GranuleFilter pending;
	// KYTY_SPEC_READ_ONE_SET: those four sets in one, kept as they grow (they only grow until Inherit or Clear), so a
	// read the granules let through and nothing pending covers costs one search, not four or five (T4, 4 Nov: two
	// thirds to three quarters of those reads). Only this state's thread reads it. `one_set`: kept for this
	// speculation (the switch as it began).
	RangeSet pending_set;
	bool     one_set = false;
	// KYTY_SPECULATE=4 (taken with one_set, when a speculation begins or its state is cleared): a range the open segment
	// already noted in the same list (the same bytes, anywhere in the segment, not only its last few) is not noted again,
	// for the lists the commit's Before walks one call a range (written: ObtainBuffer; current: EnsureBufferContents;
	// texel syncs; BDA read ranges). The open segment's noted ranges by list: cleared when it closes and on a rollback
	// (a truncated note must not hide its repeat).
	bool                                          before_merge = false;
	std::unordered_set<NoteSeenKey, NoteSeenHash> note_seen;
	uint32_t one_set_verify_n = 0, one_set_verified = 0; // (KYTY_SPEC_READ_ONE_SET_VERIFY; added 64 at a time)
	// The notes as the packet being translated found them (Mark): a refused packet leaves none (Rollback). (Its image
	// transitions stay: they are recorded, the overlay holds where they leave the images. A refused packet with
	// emitted work fails the translation, so image_access_order needs no rewind.)
	Counts   checkpoint;
	bool     checkpoint_bda_all = false;
	uint64_t checkpoint_work    = 0; // LocalVulkanRecording::RecordedWrites()
	uint64_t rollbacks          = 0; // (mode 4: Rollbacks so far, it only grows: TableBlocks' shared ring copies)
	// (Mode 4: the current register packet's Mark not taken yet; ProcessPm4Spec.)
	bool light_unmarked = false;
	// (NoteCommandWords: the run of command words not noted yet.)
	uint64_t command_begin = 0, command_end = 0;
	// What the GPU thread notes for the presenter as it runs the packets (FrameGen), noted here off it and noted by the
	// commit of the segment they are in (Speculation::After), in order before the flip that takes them: its indexed draw
	// packets (FrameGen::NoteIndexedDraws: LiveCounters::AddPm4 counts only the render thread's), its TAA dispatches
	// (FrameGen::NoteScene: the game's 3D view). Noted at the commit only: a speculation's thread translates ahead,
	// past flips; a segment not committed is translated again the normal way, which notes them itself.
	size_t indexed_draws = 0, scenes = 0;
	// The satisfied waits it pushed no WaitCheck for, every word of them given by pending writes (its own or a previous
	// speculation's): a segment with one runs as a hole through its waits, as one with a WaitCheck does, blocking where the
	// in-order path blocks (Speculation::SegmentAsHole).
	size_t covered_waits = 0;
	// The catalog's table pairs its table draws and dispatches looked up (TableTry, TableDispatch): their used_frame,
	// which only the GPU thread writes, stamped by the commit of the segment they are in (Speculation::After) as the GPU
	// thread's own lookup stamps it. Unstamped, a pair only speculations' threads used was swept as unused past
	// PairKeepFrames (TableSweepPairs), then refused ('table store', 'dispatch: not seen', 'table program') until learned
	// again. A pair once a run in its segment (consecutive draws and dispatches mostly keep theirs). The pairs live until
	// the commit: the sweep waits for no speculation live (kyty_local_speculations_live: from before the translation to
	// its Finish, after its commits).
	std::vector<uint64_t*> used_pairs;
	void NoteUsedPair(uint64_t* used_frame) {
		const size_t open = closed.empty() ? 0 : closed.back().end.used_pairs;
		if (used_pairs.size() > open && used_pairs.back() == used_frame) return;
		used_pairs.push_back(used_frame);
	}

	[[nodiscard]] Counts Sizes() const noexcept {
		return {current.size(),        written.size(),         bda.size(),         invalidated.size(), writes.size(),
		        touched_images.size(), touched_buffers.size(), clean_reads.size(), feedbacks.size(), buffer_ranges.size(),
		        sets.size(),           chain_reads.size(),     waits.size(),       cpu_copies.size(),
		        late_reads.size(),     texel_syncs.size(),     pending_buffers.size(), table_ranges.size(), pending_targets.size(),
		        indexed_draws,         scenes,                 used_pairs.size(),      left_clears.size(),
		        journal_reads.size(),  journal_words.size(),   reloc_refs.size(),  reloc_unrel.size(),
		        covered_waits,         read_values.size(),     unvalued_reads.size(), srt_verify.size(),
		        copy_dispatches.size(), forwarded_reads.size(), forwarded_bytes.size()};
	}
	// Its pending guest memory writes or a previous speculation's over the range; the ranges its work or a previous
	// one's writes.
	[[nodiscard]] bool JournalIntersects(uint64_t address, uint64_t size) const {
		return pending.MayHold(address, size) &&
		       (journal_set.Intersects(address, size) || chain_journal.Intersects(address, size));
	}
	[[nodiscard]] bool WrittenIntersects(uint64_t address, uint64_t size) const {
		return pending.MayHold(address, size) &&
		       (written_set.Intersects(address, size) || chain_written.Intersects(address, size));
	}
	// After `previous` is set: what the speculations before it not committed yet write (one committed is unlinked:
	// memory holds its writes).
	//
	// spec_inherit_lazy: the chain is walked once (its pointers). When the state before it, P, inherited exactly the
	// chain beyond it (P's chain_members equal, in order: its links change only to null or to a posted record (Unlink,
	// Finish), never back to a recorded pointer, and a state it lost is
	// never linked back into an older state's `previous`, so equal pointers are the same states; their sets no longer
	// change: P and those before it are translated or passed, and none is cleared while this thread's translator holds
	// the horizon), the union over the chain is P's sets plus P's union: chain_journal = P.journal_set + P.chain_journal,
	// chain_written likewise; pending_set = P's pending_set (which kept P's four sets as they grew) plus this state's own
	// sets; the granule filter takes P's, which holds its chain's. The same sets as the full merge, so every question
	// gets the full merge's answer.
	void Inherit() {
		thread_local std::vector<const State*> chain;
		chain.clear();
		for (const State* state = previous.load(); state != nullptr; state = state->previous.load()) chain.push_back(state);
		one_set = ReadOneSetOn();
		before_merge = ModeFour();
		note_seen.clear();
		const State* before = chain.empty() ? nullptr : chain.front();
		// (The chain beyond the state before it still the one that state inherited: compared only for a switch that uses it.)
		const bool   beyond_same = (InheritLazyOn() || OwnerIndexOn()) && before != nullptr && before->chain_ready &&
		                         before->chain_members.size() + 1 == chain.size() &&
		                         std::equal(before->chain_members.begin(), before->chain_members.end(), chain.begin() + 1);
		const bool   fast = InheritLazyOn() && beyond_same && (!one_set || before->one_set);
		// (Today's merge, over the chain walked above.)
		const auto merge_all = [&](RangeSet& journal, RangeSet& written, RangeSet& merged, GranuleFilter* filter) {
			journal.Clear();
			written.Clear();
			for (const State* state: chain) {
				state->journal_set.ForEach([&](uint64_t begin, uint64_t end) { journal.Add<true>(begin, end - begin); });
				state->written_set.ForEach([&](uint64_t begin, uint64_t end) { written.Add<true>(begin, end - begin); });
				if (filter != nullptr) filter->Merge(state->pending);
			}
			merged.Clear();
			if (one_set)
				for (const RangeSet* set: {&journal_set, &written_set, &journal, &written})
					set->ForEach([&](uint64_t begin, uint64_t end) { merged.Add<true>(begin, end - begin); });
		};
		if (fast) {
			chain_journal.AssignFrom(before->chain_journal);
			before->journal_set.ForEach([&](uint64_t begin, uint64_t end) { chain_journal.Add<true>(begin, end - begin); });
			chain_written.AssignFrom(before->chain_written);
			before->written_set.ForEach([&](uint64_t begin, uint64_t end) { chain_written.Add<true>(begin, end - begin); });
			pending.Merge(before->pending);
			pending_set.Clear();
			if (one_set) {
				pending_set.AssignFrom(before->pending_set);
				for (const RangeSet* set: {&journal_set, &written_set}) // (empty after Clear; kept for any other caller)
					set->ForEach([&](uint64_t begin, uint64_t end) { pending_set.Add<true>(begin, end - begin); });
			}
		} else {
			merge_all(chain_journal, chain_written, pending_set, &pending);
		}
		chain_members.assign(chain.begin(), chain.end());
		chain_ready = true;
		owner_index.clear();
		owner_index_ready = false;
		if (OwnerIndexOn() && !chain.empty()) {
			BuildOwnerIndex(chain, beyond_same && before->owner_index_ready ? before : nullptr);
			owner_index_ready = true;
		}
	}
	// (owner_index) `from`: the state before it, whose index holds exactly the chain beyond it (one level deeper here):
	// its spans under its own sets' (depth 0). Null: built from the whole chain, nearest first, each state's ranges
	// where no nearer state's are.
	void BuildOwnerIndex(const std::vector<const State*>& chain, const State* from) {
		thread_local std::vector<OwnerSpan> mine, pieces, merged;
		const auto spans_of = [&](const State& state, uint32_t depth) {
			mine.clear();
			state.journal_set.ForEach([&](uint64_t begin, uint64_t end) { mine.push_back({begin, end, depth}); });
			state.written_set.ForEach([&](uint64_t begin, uint64_t end) { mine.push_back({begin, end, depth}); });
			std::sort(mine.begin(), mine.end(), [](const OwnerSpan& a, const OwnerSpan& b) { return a.begin < b.begin; });
			size_t kept = 0;
			for (const auto& span: mine) {
				if (kept != 0 && span.begin <= mine[kept - 1].end) mine[kept - 1].end = std::max(mine[kept - 1].end, span.end);
				else mine[kept++] = span;
			}
			mine.resize(kept);
		};
		// out = top, and bottom's spans (depth + add) where top has none.
		const auto under = [&](const std::vector<OwnerSpan>& top, const std::vector<OwnerSpan>& bottom, uint32_t add,
		                       std::vector<OwnerSpan>& out) {
			pieces.clear();
			size_t j = 0;
			for (const auto& span: bottom) {
				uint64_t at = span.begin;
				while (j < top.size() && top[j].end <= at) ++j;
				for (size_t k = j; k < top.size() && top[k].begin < span.end; ++k) {
					if (top[k].begin > at) pieces.push_back({at, top[k].begin, span.depth + add});
					at = std::max(at, top[k].end);
				}
				if (at < span.end) pieces.push_back({at, span.end, span.depth + add});
			}
			out.clear();
			std::merge(top.begin(), top.end(), pieces.begin(), pieces.end(), std::back_inserter(out),
			           [](const OwnerSpan& a, const OwnerSpan& b) { return a.begin < b.begin; });
		};
		if (from != nullptr) {
			spans_of(*from, 0);
			under(mine, from->owner_index, 1, owner_index);
			return;
		}
		owner_index.clear();
		for (uint32_t depth = 0; depth < chain.size(); ++depth) {
			spans_of(*chain[depth], depth);
			under(owner_index, mine, 0, merged);
			owner_index.swap(merged);
		}
	}
	// (owner_index) The state the chain walk from `previous` stops at for [address, address + bytes) (the first whose
	// journal_set or written_set intersects it), from the index: the nearest span's depth, the links from here to it
	// still those Inherit found (the states nearer have none of their sets over it: they do not change). Null: no index,
	// no span over it, or a link changed (unlinked or relinked to a record since): the walk decides.
	[[nodiscard]] const State* IndexedState(uint64_t address, uint64_t bytes) const {
		if (!owner_index_ready) return nullptr;
		const uint64_t end   = address + bytes;
		uint32_t       depth = UINT32_MAX;
		for (auto it = std::upper_bound(owner_index.begin(), owner_index.end(), address,
		                                [](uint64_t at, const OwnerSpan& span) { return at < span.end; });
		     it != owner_index.end() && it->begin < end; ++it)
			depth = std::min(depth, it->depth);
		if (depth == UINT32_MAX) {
			return nullptr;
		}
		const State* state = previous.load();
		for (uint32_t k = 0;; ++k) {
			if (state != chain_members[k]) {
				return nullptr;
			}
			if (k == depth) break;
			state = state->previous.load();
		}
		return state;
	}
	// An image as the latest speculation before it leaves it (null: none used it).
	[[nodiscard]] const ImageEntry* ChainImage(const Image* image, uint64_t serial) const {
		for (const State* state = previous.load(); state != nullptr; state = state->previous.load())
			if (const auto found = state->overlay_index.find(image); found != state->overlay_index.end())
				return state->overlay[found->second].serial == serial ? &state->overlay[found->second] : nullptr;
		return nullptr;
	}
	[[nodiscard]] Counts Sealed() const noexcept { return closed.empty() ? Counts {} : closed.back().end; }
	// spec_copy_image_refuse: whether the open segment writes anything (a journaled copy or guest memory write, made in
	// its After; a range its work writes on the GPU, obtained in its Before), and whether it writes over a range.
	[[nodiscard]] bool OpenSegmentWritesAny() const noexcept {
		return !open_journal_set.Empty() || written.size() > Sealed().written;
	}
	[[nodiscard]] bool OpenSegmentWrites(uint64_t address, uint64_t size) const {
		if (size == 0) return false;
		if (open_journal_set.Intersects(address, size)) return true;
		for (size_t i = Sealed().written; i < written.size(); ++i)
			if (written[i].begin < address + size && address < written[i].end) return true;
		return false;
	}
	// ... over an image's bytes, its metadata or its stencil plane (an ImageInfo), as the depth layers2 target's test
	// (and the plane, which the normal path's refresh uploads when GPU work wrote it: MarkStencilModified).
	template <typename Info>
	[[nodiscard]] bool OpenSegmentWritesImage(const Info& info) const {
		return OpenSegmentWritesImage(info, info.metadata);
	}
	template <typename Info, typename Metadata>
	[[nodiscard]] bool OpenSegmentWritesImage(const Info& info, const Metadata& metadata) const {
		return OpenSegmentWrites(info.data.address, info.data.size) ||
		       (metadata.kind != decltype(metadata.kind)::None && OpenSegmentWrites(metadata.range.address, metadata.range.size)) ||
		       (info.HasStencil() && OpenSegmentWrites(info.stencil.address, info.stencil.size));
	}

	void NoteCurrent(uint64_t address, uint64_t size) {
		if (NoteOnce(1, current, Sealed().current, address, size)) {
			current_set.Add<true>(address, size);
		}
	}
	void NoteWritten(uint64_t address, uint64_t size) {
		++open_gen;
		if (NoteOnce(0, written, Sealed().written, address, size)) {
			written_set.Add<true>(address, size);
			pending.Add(address, size);
			if (one_set) {
				pending_set.Add<true>(address, size);
			}
		}
	}
	void NoteInvalidated(uint64_t address, uint64_t size) { (void)Note(invalidated, Sealed().invalidated, address, size); }
	void NoteCleanRead(uint64_t address, uint64_t size) {
		(void)Note(clean_reads, Sealed().clean_reads, address, size);
		if (read_values_on) (void)Note(unvalued_reads, Sealed().unvalued_reads, address, size);
	}
	// A clean read made through ReadJournaled, `data` the bytes it gave the translation (read_values_on: kept).
	void NoteCleanReadValue(uint64_t address, uint64_t size, const void* data) {
		if (!read_values_on || size == 0 || size > ReadValue::MaxBytes) return NoteCleanRead(address, size);
		(void)Note(clean_reads, Sealed().clean_reads, address, size);
		// (The same bytes read again in the open segment: one record.)
		if (read_values.size() > Sealed().read_values && read_values.back().address == address &&
		    read_values.back().size == size && std::memcmp(read_values.back().bytes.data(), data, size) == 0)
			return;
		auto& value   = read_values.emplace_back();
		value.address = address;
		value.size    = static_cast<uint32_t>(size);
		std::memcpy(value.bytes.data(), data, size);
	}
	void NoteBufferRange(uint64_t address, uint64_t size) { (void)Note(buffer_ranges, Sealed().buffer_ranges, address, size); }
	// The command words a speculation's thread translated (ProcessPm4Spec, at their guest addresses): clean reads of
	// the segment they are in, a range for each run of consecutive packets (no command word was in any read set, so a
	// write into a command buffer between translation and commit, by the work committed before it, went unseen).
	void NoteCommandWords(uint64_t address, uint64_t size) {
		if (command_end != 0 && address == command_end) {
			command_end += size;
			return;
		}
		FlushCommandWords();
		command_begin = address;
		command_end   = address + size;
	}
	void FlushCommandWords() {
		if (command_end > command_begin) NoteCleanRead(command_begin, command_end - command_begin);
		command_begin = command_end = 0;
	}
	void NoteTableRange(uint64_t address, uint64_t size) { (void)Note(table_ranges, Sealed().table_ranges, address, size); }
	void NoteCpuCopy(uint64_t address, uint64_t size) { (void)Note(cpu_copies, Sealed().cpu_copies, address, size); }
	void NoteTexelSync(uint64_t address, uint64_t size) { (void)NoteOnce(2, texel_syncs, Sealed().texel_syncs, address, size); }
	// A BDA read range for the commit's preparation (GpuResourceManager::PrepareBdaReadRanges under a speculation); under
	// before_merge not again when the open segment noted the same range.
	void NoteBda(const GuestRange& range) {
		if (before_merge && !note_seen.insert({range.address, range.address + range.size, 3}).second) return;
		bda.push_back(range);
	}
	void NoteLateRead(uint64_t address, uint64_t size, uint64_t since) {
		if (late_reads.size() > Sealed().late_reads && late_reads.back().end == address && late_reads.back().since == since)
			late_reads.back().end = address + size;
		else
			late_reads.push_back({address, address + size, since});
	}
	void NoteSet(uint64_t set) {
		if (sets.size() == Sealed().sets || sets.back() != set) sets.push_back(set);
	}
	void NotePendingSetUse() {
		if (pending_set_use_overflow) return;
		// The emitted draw or dispatch follows NoteSet, even when the descriptor bind was elided.
		const size_t sealed = closed.empty() ? 0 : closed.back().pending_set_uses_end;
		const uint64_t set = sets.back();
		if (pending_set_use_count > sealed && pending_set_uses[pending_set_use_count - 1].set == set) return;
		if (pending_set_use_count == CommitImageScratchCapacity) {
			pending_set_use_overflow = true;
			return;
		}
		if (!pending_set_uses) {
			pending_set_uses.reset(new (std::nothrow) PendingSetUse[CommitImageScratchCapacity]);
			if (!pending_set_uses) {
				pending_set_use_overflow = true;
				return;
			}
		}
		pending_set_uses[pending_set_use_count++] = {set, ++image_access_order};
	}
	// What it holds of surface metadata clears (TextureCache::IsMetaCleared), by slice (all: UINT32_MAX), from a segment
	// on: found not cleared (the commit checks it before the segments that relied on it, first..last); consumed by a
	// hole whose draw the normal path clears a target for (NativeXprEmitTargets, TableTransit: the segment after it
	// finds it not cleared, checked as well); cleared by a hole (a compute clear the normal path consumes: the draws
	// after it are holes that apply it).
	struct MetaFact {
		uint64_t address = 0;
		uint32_t slice   = 0;
		bool     cleared = false;
		size_t   first = 0, last = 0;
		bool     dcc   = false; // a predicted DCC fill's clear (spec_predict_dcc): not a fact about other metadata
	};
	std::vector<MetaFact> meta_facts;
	// Sampled DCC images a segment bound with their clears pending, as the normal path's FindTexture leaves them
	// (TextureCache::DccClearLeftPending): the commit checks the image's serial and validity unmoved (a metadata change
	// PrepareDccClear would make, or any other the image's proof rests on, stops the segment).
	struct LeftClear {
		const Image* image    = nullptr;
		uint64_t     serial   = 0;
		uint64_t     validity = 0;
		size_t       segment  = 0;
	};
	std::vector<LeftClear> left_clears;
	std::vector<uint64_t> consume_pending; // (its holes' clears, registered: ConsumePendingAdd)
	void ReleaseConsumePending() {
		for (const auto key: consume_pending) ConsumePendingAdd(key, false);
		consume_pending.clear();
	}
	// (spec_predict_dcc=3) another speculation's hole will consume the clear of `address` / `slice` before this one commits.
	[[nodiscard]] bool ConsumedElsewhere(uint64_t address, uint32_t slice) const {
		if (!ConsumePendingOn()) return false;
		const auto key  = ConsumeKey(address, slice);
		const auto mine = static_cast<uint32_t>(std::ranges::count(consume_pending, key));
		std::lock_guard lock(ConsumePendingLock());
		const auto found = ConsumePendingMap().find(key);
		return found != ConsumePendingMap().end() && found->second > mine;
	}

	// IsMetaCleared's answer for the open segment from the latest fact: 1 cleared, 0 not, -1 none (the cache answers).
	// Without one of its own, as a speculation before it not committed yet leaves the surface: cleared by a hole of
	// its (the draw here is a hole that applies the clear), or not (noted: the commit checks it).
	// (`dcc_ok` false: a surface the caller knows is not DCC, which predicted DCC clears are not about.)
	[[nodiscard]] int KnownMeta(uint64_t address, uint32_t slice, bool dcc_ok = true) noexcept {
		MetaFact* latest = nullptr;
		for (auto& fact: meta_facts)
			if (fact.address == address && (fact.slice == slice || fact.slice == UINT32_MAX) && fact.first <= closed.size() &&
			    (dcc_ok || !fact.dcc) && (latest == nullptr || fact.first >= latest->first))
				latest = &fact;
		if (latest != nullptr) {
			if (latest->cleared) return 1;
			latest->last = std::max(latest->last, closed.size());
			return 0;
		}
		for (const State* state = previous.load(); state != nullptr; state = state->previous.load()) {
			const MetaFact* last = nullptr;
			for (const auto& fact: state->meta_facts)
				if (fact.address == address && (fact.slice == slice || fact.slice == UINT32_MAX) && (dcc_ok || !fact.dcc) &&
				    (last == nullptr || fact.first >= last->first))
					last = &fact;
			if (last == nullptr) continue;
			if (last->cleared && !ConsumedElsewhere(address, slice)) return 1;
			NoteMetaRead(address, slice);
			return 0;
		}
		return -1;
	}
	void NoteMetaRead(uint64_t address, uint32_t slice) {
		meta_facts.push_back({address, slice, false, closed.size(), closed.size()});
	}
	// The open segment's packet is a hole that consumes the clear / clears the surface.
	void ConsumeMeta(uint64_t address, uint32_t slice) {
		meta_facts.push_back({address, slice, false, closed.size() + 1, closed.size() + 1});
		if (ConsumePendingOn()) {
			const auto key = ConsumeKey(address, slice);
			consume_pending.push_back(key);
			ConsumePendingAdd(key, true);
		}
	}
	void PredictClear(uint64_t address, bool dcc = false) {
		meta_facts.push_back({address, UINT32_MAX, true, closed.size() + 1, closed.size() + 1, dcc});
	}
	void Journal(uint64_t address, uint64_t value, uint32_t size, bool copy = false,
	             HostWriteKind host_kind = HostWriteKind::Other) {
		writes.push_back({address, value, size, copy, false, host_kind});
		journal_set.Add<true>(address, size);
		pending.Add(address, size);
		if (one_set) {
			pending_set.Add<true>(address, size);
		}
		open_journal_set.Add<true>(address, size);
		if (copy) {
			open_copy_sources.Add<true>(value, size);
		}
		++open_gen;
	}
	// The words at `address` as the translation reads them: as the processor's pending writes leave them (in order it
	// writes before the commands after it; a copy's word is its source's), its own, then a previous speculation's;
	// false when one is the GPU's (its own work's or a previous one's), a write it took back (a hole's, made before the
	// work after it) or a copy's source a write is pending over. A word a previous one gives is noted (chain_reads),
	// one memory gives is a clean read (`clean`: noted; the source a copy of its own reads too).
	[[nodiscard]] bool ReadJournaled(uint64_t address, uint32_t count, uint32_t* out, bool clean = true) {
		// (Mostly nothing pending over the words: one look for all of them.)
		const uint64_t bytes = uint64_t {4} * count;
		if (bytes != 0 && !pending.MayHold(address, bytes)) {
			if (clean && forward_owner != nullptr && ReadForwarded(address, out, bytes)) {
				return true;
			}
			if (!CopyGuest(out, address, bytes)) return false;
			if (clean) NoteCleanReadValue(address, bytes, out);
			return true;
		}
		// (KYTY_SPEC_READ_ONE_SET: none of the four sets over it, one search; one of them over it, the chain unlinked
		// meanwhile: the three without the chain's journal, as before.)
		const bool none  = one_set && bytes != 0 && !pending_set.Intersects(address, bytes);
		if (none) VerifyOneSet(address, bytes);
		const bool clear = none || (bytes != 0 && (!one_set || previous.load(std::memory_order_acquire) == nullptr) &&
		                            !journal_set.Intersects(address, bytes) && !written_set.Intersects(address, bytes) &&
		                            !chain_written.Intersects(address, bytes) &&
		                            (previous.load(std::memory_order_acquire) == nullptr ||
		                             !chain_journal.Intersects(address, bytes)));
		if (clear) {
			// (Its chain unlinked meanwhile, with a pending write over it when it began: a late read.)
			const bool read_late =
			    !none && clean && log_end != nullptr && LateReads() && chain_journal.Intersects(address, bytes);
			const uint64_t since = read_late ? log_end->load(std::memory_order_acquire) : 0;
			if (!read_late && clean && forward_owner != nullptr && ReadForwarded(address, out, bytes)) {
				return true;
			}
			if (!CopyGuest(out, address, bytes)) return false;
			if (read_late) NoteLateRead(address, bytes, since);
			else if (clean) NoteCleanReadValue(address, bytes, out);
			return true;
		}
		// (KYTY_SPECULATE_COPY_RUNS, live speculate_copy_runs 0: word by word, as before.)
		static auto& copy_runs = LiveSwitch::Find("speculate_copy_runs", 1);
		if (count > 1 && copy_runs.load(std::memory_order_relaxed) != 0)
			if (const auto run = ReadCopyRun(address, count, out); run != Run::NotOne) return run == Run::Read;
		// Mixed journal reads use the word resolver. Cross-queue forwarding is attempted only for whole clean spans.
		for (uint32_t i = 0; i < count; ++i) {
			const uint64_t at = address + 4ull * i;
			const State*   by = nullptr;
			if (!ReadWord(at, out[i], by)) return false;
			if (by == nullptr && clean && std::exchange(late, false)) NoteLateRead(at, 4, late_since);
			else if (by == nullptr && clean) NoteCleanReadValue(at, 4, &out[i]);
			else if (by != nullptr && by != this) chain_reads.push_back({at, out[i]});
		}
		return true;
	}

	// Guest memory as a speculation's thread reads it: a page the GPU wrote (read-protected) is not read, the
	// speculation refused, instead of the fault reading it back through the GPU thread (SendCommandSync), which
	// may wait for this thread: a mode 4 hang at the stone arch had a speculation thread fault in TableEvaluate
	// holding the catalog's shared lock while the GPU thread waited for it exclusively (10-31). The callers' page
	// checks race with watchers added meanwhile.
	[[nodiscard]] bool CopyGuest(void* out, uint64_t address, uint64_t bytes) noexcept {
		if (t_backing_copy != nullptr) return t_backing_copy(out, address, bytes); // (spec_nofault_journal)
		// (KYTY_WRITE_GUARD_SPEC: a page a guest write of the GPU thread guards, through the backing view: its bytes.)
		if (const auto* backing = WriteGuard::GuardedBacking(address, bytes)) {
			std::memcpy(out, backing, bytes);
			return true;
		}
#if !defined(_WIN32)
		// (Linux, KYTY_SPEC_BACKING_READS / live spec_backing_reads 1: GuardedCopy is a pread of
		// /proc/self/mem there, a system call per read under the mmap lock, and it reads a page
		// mprotect read-protected. A page a read watcher guards is refused, as the fault refuses it
		// on Windows; any other through the backing view.)
		static auto& backing_reads = LiveSwitch::Find("spec_backing_reads", 1);
		if (backing_reads.load(std::memory_order_relaxed) != 0) {
			if (Libs::LibKernel::Memory::ReadFaults(address, bytes)) {
				if (refused == nullptr) refused = "GPU-written guest memory (read watched)";
				return false;
			}
			if (Libs::LibKernel::Memory::TryReadBackingToHost(address, out, bytes)) return true;
		}
#endif
		if (Common::GuardedCopy(out, reinterpret_cast<const void*>(address), bytes) == 0) return true;
		if (refused == nullptr) refused = "GPU-written guest memory (read fault)";
		return false;
	}
	// One word (ReadJournaled): `by` the speculation whose pending write gave it (null: memory).
	// KYTY_SPEC_READ_ONE_SET_VERIFY: a read pending_set cleared, every Nth through the four searches as well.
	void VerifyOneSet(uint64_t address, uint64_t bytes) {
		const auto every = ReadOneSetVerifyEvery();
		if (every <= 0 || ++one_set_verify_n < every) return;
		one_set_verify_n = 0;
		const auto* chain = previous.load(std::memory_order_acquire);
		const bool  clear = !journal_set.Intersects(address, bytes) && !written_set.Intersects(address, bytes) &&
		                   !chain_written.Intersects(address, bytes) &&
		                   (chain == nullptr || !chain_journal.Intersects(address, bytes));
		if (++one_set_verified == 64) {
			LiveCounters::Add(LiveCounters::SpecOneSetVerified, 64);
			one_set_verified = 0;
		}
		if (clear) return;
		LiveCounters::Add(LiveCounters::SpecOneSetMismatch);
		static std::atomic<uint32_t> reports {0};
		if (reports.fetch_add(1, std::memory_order_relaxed) < 8)
			std::printf("SPEC_ONE_SET_MISMATCH address=0x%llx bytes=%llu journal=%d written=%d chain_written=%d chain_journal=%d "
			            "chained=%d\n",
			            static_cast<unsigned long long>(address), static_cast<unsigned long long>(bytes),
			            journal_set.Intersects(address, bytes) ? 1 : 0, written_set.Intersects(address, bytes) ? 1 : 0,
			            chain_written.Intersects(address, bytes) ? 1 : 0, chain_journal.Intersects(address, bytes) ? 1 : 0,
			            chain != nullptr ? 1 : 0);
	}
	[[nodiscard]] bool ReadWord(uint64_t at, uint32_t& value, const State*& by) {
		late = false;
		if (journal_set.Intersects(at, 4)) return Resolve(*this, at, value, by);
		if (written_set.Intersects(at, 4)) return false;
		if (chain_journal.Intersects(at, 4)) {
			// (owner_index: the state the walk below stops at, found by the index; neither set over it cannot happen
			// there, the walk decides then.)
			if (const State* state = IndexedState(at, 4); state != nullptr) {
				if (state->journal_set.Intersects(at, 4)) return Resolve(*state, at, value, by);
				if (state->written_set.Intersects(at, 4)) return false;
			}
			for (const State* state = previous.load(); state != nullptr; state = state->previous.load()) {
				if (state->journal_set.Intersects(at, 4)) {
					return Resolve(*state, at, value, by);
				}
				if (state->written_set.Intersects(at, 4)) {
					return false;
				}
			}
			// (Its speculation or record unlinked since it began: a late read, the log's end taken before it.)
			if (log_end != nullptr && LateReads() && !chain_written.Intersects(at, 4))
				late = true, late_since = log_end->load(std::memory_order_acquire);
		}
		// (A previous speculation's work's; a write of one finished since is in memory, or will be: a clean read.)
		if (chain_written.Intersects(at, 4)) return false;
		return CopyGuest(&value, at, 4);
	}
	// The words ReadWord gives one by one, in one read when one copy gives them all: the latest pending write over any
	// of them (of this speculation, else of the first one before it with any) is a copy over all of them, with nothing
	// pending over its source and no write of the work of a speculation walked before it over them. (The game's 4 MiB
	// copy of its constants each frame put every descriptor read there on the word path: ~11% of a speculation's
	// thread.) NotOne: not that case, the word path decides.
	enum class Run { NotOne, Read, Refused };
	[[nodiscard]] Run ReadCopyRun(uint64_t address, uint32_t count, uint32_t* out) {
		const uint64_t bytes = uint64_t {4} * count;
		const State*   owner = nullptr;
		if (journal_set.Intersects(address, bytes)) {
			owner = this;
		} else {
			if (written_set.Intersects(address, bytes) || !chain_journal.Intersects(address, bytes)) return Run::NotOne;
			// (owner_index: the state the walk below stops at, found by the index; neither set over it cannot happen
			// there, the walk decides then.)
			bool decided = false;
			if (const State* state = IndexedState(address, bytes); state != nullptr) {
				if (state->written_set.Intersects(address, bytes)) return Run::NotOne;
				if (state->journal_set.Intersects(address, bytes)) owner = state, decided = true;
			}
			if (!decided) {
				for (const State* state = previous.load(); state != nullptr && owner == nullptr; state = state->previous.load()) {
					if (state->written_set.Intersects(address, bytes)) {
						return Run::NotOne;
					}
					if (state->journal_set.Intersects(address, bytes)) owner = state;
				}
			}
			if (owner == nullptr) return Run::NotOne;
		}
		const auto latest = std::find_if(owner->writes.rbegin(), owner->writes.rend(), [&](const MemoryWrite& write) {
			return write.address < address + bytes && address < write.address + write.size;
		});
		if (latest == owner->writes.rend() || !latest->copy || latest->address > address ||
		    address + bytes > latest->address + latest->size)
			return Run::NotOne;
		const auto source = latest->value + (address - latest->address);
		if (owner->JournalIntersects(source, bytes) || owner->WrittenIntersects(source, bytes)) return Run::Refused;
		if (!CopyGuest(out, source, bytes)) return Run::Refused;
		// (Unvalued: the copy may be an earlier segment's; in order the reader gets the source's bytes as that segment's
		// commit copies them, not as the reading segment's commit finds them, where a by-value check would compare; any
		// write logged over the source since the speculation began stops it.)
		if (owner == this) {
			NoteCleanRead(source, bytes);
			const auto entry = static_cast<size_t>(latest.base() - writes.cbegin()) - 1;
			NoteJournalRead(address, static_cast<uint32_t>(bytes), entry, out);
		} else {
			for (uint32_t i = 0; i < count; ++i) chain_reads.push_back({address + 4ull * i, out[i]});
		}
		return Run::Read;
	}
	// The word `state`'s latest pending write over it gives (a copy: its source's, with no write of that speculation
	// or an earlier one pending over the source). The latest write over any of its bytes must hold the whole word: one over
	// part of it (an odd-sized or unaligned copy after an earlier write over the whole word) leaves the word made of two
	// writes' bytes, which none gives: not served (before, the earlier whole write's word was served, its bytes that the
	// later write changed stale).
	[[nodiscard]] bool Resolve(const State& state, uint64_t at, uint32_t& value, const State*& by) {
		const auto latest = std::find_if(state.writes.rbegin(), state.writes.rend(), [&](const MemoryWrite& write) {
			return write.address < at + 4 && at < write.address + write.size;
		});
		if (latest == state.writes.rend()) return false;
		if (latest->address > at || at + 4 > latest->address + latest->size) return false;
		by = &state;
		const auto entry = static_cast<size_t>(latest.base() - state.writes.begin()) - 1;
		if (!latest->copy) {
			value = static_cast<uint32_t>(latest->value);
			if (&state == this) NoteJournalRead(at, 4, entry, &value);
			return true;
		}
		const auto source = latest->value + (at - latest->address);
		if (state.JournalIntersects(source, 4) || state.WrittenIntersects(source, 4)) return false;
		if (!CopyGuest(&value, source, 4)) return false;
		if (&state == this) {
			NoteCleanRead(source, 4);
			NoteJournalRead(at, 4, entry, &value);
		}
		return true;
	}
	// (As Note: within the open segment's last few, the same write's words taken again are noted once, and the next
	// words of the last one extend it when it was noted since the packet's Mark: Rollback cuts records and words
	// together, so a record from before it is never grown.)
	void NoteJournalRead(uint64_t address, uint32_t bytes, size_t entry, const uint32_t* taken) {
		if (!journal_reads_on || bytes == 0) return;
		const auto first =
		    std::max(Sealed().journal_reads, journal_reads.size() - std::min<size_t>(journal_reads.size(), 8));
		for (size_t i = journal_reads.size(); i > first; --i) {
			auto& read = journal_reads[i - 1];
			if (read.entry != entry) continue;
			if (read.address <= address && address + bytes <= read.address + read.bytes &&
			    (address - read.address) % 4 == 0 &&
			    std::memcmp(journal_words.data() + read.words + (address - read.address) / 4, taken, bytes) == 0)
				return;
			if (i == journal_reads.size() && i > checkpoint.journal_reads && read.address + read.bytes == address &&
			    read.words + read.bytes / 4 == journal_words.size()) {
				journal_words.insert(journal_words.end(), taken, taken + bytes / 4);
				read.bytes += bytes;
				return;
			}
		}
		journal_reads.push_back({address, entry, static_cast<uint32_t>(journal_words.size()), bytes});
		journal_words.insert(journal_words.end(), taken, taken + bytes / 4);
	}

	void Mark(uint64_t work) noexcept {
		checkpoint         = Sizes();
		checkpoint_bda_all = bda_all;
		checkpoint_work    = work;
	}
	// (Mode 4, a table dispatch taken again: RenderExecutor::TableDispatch) The notes since `mark` (taken within the
	// packet: Sizes, bda_all) taken back as Rollback takes back the packet's; the packet's own checkpoint kept.
	void RollbackTo(const Counts& mark, bool mark_bda_all) {
		const auto packet         = checkpoint;
		const bool packet_bda_all = checkpoint_bda_all;
		checkpoint                = mark;
		checkpoint_bda_all        = mark_bda_all;
		Rollback();
		checkpoint         = packet;
		checkpoint_bda_all = packet_bda_all;
		// (NoteJournalRead grows the last record when it was noted since the packet's Mark, which `mark` may be after: a
		// record from before `mark` grown since keeps its words only to `mark`, so its bytes are cut to them.)
		if (journal_reads.size() == mark.journal_reads && mark.journal_reads > 0) {
			auto&        last  = journal_reads.back();
			const size_t words = journal_words.size() - std::min<size_t>(journal_words.size(), last.words);
			last.bytes         = static_cast<uint32_t>(std::min<size_t>(last.bytes, words * 4));
		}
	}
	// (The cumulative sets keep what the packet noted: they only make later decisions more careful.)
	void Rollback() {
		++rollbacks;
		note_seen.clear(); // (before_merge)
		TouchSeenReset();
		current.resize(std::min(current.size(), checkpoint.current));
		written.resize(std::min(written.size(), checkpoint.written));
		bda.resize(std::min(bda.size(), checkpoint.bda));
		invalidated.resize(std::min(invalidated.size(), checkpoint.invalidated));
		writes.resize(std::min(writes.size(), checkpoint.writes));
		touched_images.resize(std::min(touched_images.size(), checkpoint.touched_images));
		touched_buffers.resize(std::min(touched_buffers.size(), checkpoint.touched_buffers));
		clean_reads.resize(std::min(clean_reads.size(), checkpoint.clean_reads));
		feedbacks.resize(std::min(feedbacks.size(), checkpoint.feedbacks));
		buffer_ranges.resize(std::min(buffer_ranges.size(), checkpoint.buffer_ranges));
		sets.resize(std::min(sets.size(), checkpoint.sets));
		chain_reads.resize(std::min(chain_reads.size(), checkpoint.chain_reads));
		waits.resize(std::min(waits.size(), checkpoint.waits));
		cpu_copies.resize(std::min(cpu_copies.size(), checkpoint.cpu_copies));
		late_reads.resize(std::min(late_reads.size(), checkpoint.late_reads));
		texel_syncs.resize(std::min(texel_syncs.size(), checkpoint.texel_syncs));
		pending_buffers.resize(std::min(pending_buffers.size(), checkpoint.pending_buffers));
		table_ranges.resize(std::min(table_ranges.size(), checkpoint.table_ranges));
		pending_targets.resize(std::min(pending_targets.size(), checkpoint.pending_targets));
		indexed_draws = std::min(indexed_draws, checkpoint.indexed_draws);
		scenes        = std::min(scenes, checkpoint.scenes);
		used_pairs.resize(std::min(used_pairs.size(), checkpoint.used_pairs));
		left_clears.resize(std::min(left_clears.size(), checkpoint.left_clears));
		journal_reads.resize(std::min(journal_reads.size(), checkpoint.journal_reads));
		journal_words.resize(std::min(journal_words.size(), checkpoint.journal_words));
		reloc_refs.resize(std::min(reloc_refs.size(), checkpoint.reloc_refs));
		reloc_unrel.resize(std::min(reloc_unrel.size(), checkpoint.reloc_unrel));
		covered_waits = std::min(covered_waits, checkpoint.covered_waits);
		read_values.resize(std::min(read_values.size(), checkpoint.read_values));
		copy_dispatches.resize(std::min(copy_dispatches.size(), checkpoint.copy_dispatches));
		forwarded_reads.resize(std::min(forwarded_reads.size(), checkpoint.forwarded_reads));
		forwarded_bytes.resize(std::min(forwarded_bytes.size(), checkpoint.forwarded_bytes));
		unvalued_reads.resize(std::min(unvalued_reads.size(), checkpoint.unvalued_reads));
		srt_verify.resize(std::min(srt_verify.size(), checkpoint.srt_verify));
		bda_all = checkpoint_bda_all;
	}

	// A translation's own number (never 0, never reused: Clear takes a new one), which the image sets it proposes carry
	// (TableImageSet::proposer): another translation does not take them from a role's last / previous set.
	[[nodiscard]] static uint64_t NextId() noexcept {
		static std::atomic<uint64_t> next {0};
		return next.fetch_add(1, std::memory_order_relaxed) + 1;
	}
	uint64_t id = NextId();

	void Clear() {
		command_begin = command_end = 0;
		id            = NextId();
		TouchSeenReset();
		current.clear();
		written.clear();
		invalidated.clear();
		clean_reads.clear();
		feedbacks.clear();
		buffer_ranges.clear();
		sets.clear();
		pending_set_uses.reset();
		pending_set_use_count = 0;
		pending_set_use_overflow = false;
		image_access_order = 0;
		chain_reads.clear();
		waits.clear();
		journal_reads.clear();
		journal_words.clear();
		journal_reads_on = kyty_local_speculate_mode.load(std::memory_order_relaxed) == 4;
		read_values.clear();
		forward_owner = nullptr;
		copy_dispatches.clear();
		copy_dispatch_overflow = false;
		forwarded_reads.clear();
		forwarded_bytes.clear();
		unvalued_reads.clear();
		read_values_on = journal_reads_on;
		covered_waits  = 0;
		cpu_copies.clear();
		late_reads.clear();
		texel_syncs.clear();
		pending_buffers.clear();
		table_ranges.clear();
		pending_targets.clear();
		target_failed     = false;
		target_failed_why = nullptr;
		images_failed     = false;
		any_resolve       = false;
		any_general_restore = false;
		srt_verify.clear();
		srt_failed = false;
		draw_verifies.clear();
		indexed_draws = 0;
		scenes        = 0;
		light_unmarked = false;
		used_pairs.clear();
		reloc_refs.clear();
		reloc_unrel.clear();
		reloc_on = false;
		late = false;
		bda.clear();
		bda_all = false;
		writes.clear();
		touched_images.clear();
		SettleProposedSets(0, true); // (spec_worker_sets: those never committed, aside)
		touched_buffers.clear();
		current_set.Clear();
		written_set.Clear();
		journal_set.Clear();
		open_journal_set.Clear();
		open_copy_sources.Clear();
		closed.clear();
		ReleaseConsumePending();
		meta_facts.clear();
		left_clears.clear();
		overlay.clear();
		overlay_index.clear();
		used.clear();
		refused     = nullptr;
		stop        = false;
		camera_left = false;
		previous    = nullptr;
		chain_journal.Clear();
		chain_written.Clear();
		chain_members.clear();
		chain_ready = false;
		owner_index.clear();
		owner_index_ready = false;
		pending.Clear();
		pending_set.Clear();
		one_set = ReadOneSetOn();
		before_merge = ModeFour();
		note_seen.clear();
		if (one_set_verified != 0)
			LiveCounters::Add(LiveCounters::SpecOneSetVerified, std::exchange(one_set_verified, 0));
	}
	// The open segment ends (its command buffers: the recorder's first `recorded_count`): its image uses taken from
	// the overlay.
	void CloseSegment(size_t recorded_count) {
		FlushCommandWords(); // (the segment's command words among its reads)
		const auto*  previous_segment = closed.empty() ? nullptr : &closed.back();
		const size_t pending_from     = previous_segment != nullptr ? previous_segment->end.pending_buffers : 0;
		const bool   image_index      = ModeFour();
		const auto*  previous_index   = image_index && previous_segment != nullptr ? &previous_segment->commit_image_index : nullptr;
		const size_t sets_from        = previous_index != nullptr ? previous_segment->end.sets : 0;
		const size_t targets_from     = previous_index != nullptr ? previous_segment->end.pending_targets : 0;
		const size_t proposal_from    = previous_index != nullptr ? previous_index->proposal_end : 0;
		const size_t completion_from  = previous_index != nullptr ? previous_index->completion_end : 0;
		// Start the next segment with an empty touch filter.
		TouchSeenReset();
		auto& segment    = closed.emplace_back();
		segment.end      = Sizes();
		segment.bda_all  = bda_all;
		// Summarize pending buffers on the translating thread before publishing the segment.
		if (pending_buffers.size() > pending_from) {
			auto& summary = segment.pending_summary;
			summary.valid = true;
			for (size_t i = pending_from; i < pending_buffers.size(); ++i) {
				const auto& entry   = pending_buffers[i];
				summary.any_pending = summary.any_pending || entry.pending;
				summary.min_since   = std::min(summary.min_since, entry.since);
				summary.begin       = std::min(summary.begin, entry.address);
				summary.end         = std::max(summary.end, entry.address + entry.size);
			}
		}
		segment.recorded = recorded_count;
		for (const auto index: used) {
			auto& entry = overlay[index];
			segment.images.push_back({entry.image, entry.serial, entry.found, entry.state,
			                          std::move(entry.found_subresources), entry.subresources, entry.found_group,
			                          entry.group, entry.found_buffer_modified, entry.sample_lo, entry.sample_hi,
			                          entry.sample_other, entry.found_cpu_dirty, entry.found_validity,
			                          entry.found_stencil_modified, entry.writes, false, entry.not_sampled, false,
			                          entry.layer_lo, entry.layer_hi, entry.layer_other, entry.layer_nontarget,
			                          entry.general_read_use, entry.first_general_to_sro});
			entry.used = false;
		}
		if (image_index) {
			auto& plan = segment.commit_image_index;
			// Proposals append in open-segment order, including those left by a refused packet.
			plan.proposal_first   = proposal_from;
			plan.proposal_end     = proposed_sets.size();
			plan.completion_first = completion_from;
			plan.completion_end   = completion_from;
			for (size_t i = proposal_from; i < plan.proposal_end; ++i)
				plan.completion_end += proposed_sets[i].pending_image_slots;
			if (pending_targets.size() > targets_from) {
				plan.uses.reserve(segment.images.size());
				for (size_t i = 0; i < segment.images.size(); ++i) plan.uses.emplace_back(segment.images[i].image, i);
				std::ranges::sort(plan.uses, [](const auto& a, const auto& b) {
					return a.first == b.first ? a.second < b.second : std::less<const Image*> {}(a.first, b.first);
				});
			}
			// An earlier set can conflict only if an earlier proposal had pending slots.
			if (completion_from != 0 && sets.size() > sets_from) {
				plan.bound_sets.assign(sets.begin() + static_cast<ptrdiff_t>(sets_from), sets.end());
				std::ranges::sort(plan.bound_sets);
				plan.bound_sets.erase(std::unique(plan.bound_sets.begin(), plan.bound_sets.end()), plan.bound_sets.end());
			}
		}
		used.clear();
		segment.pending_set_uses_end = pending_set_use_count;
		segment.pending_set_use_overflow = std::exchange(pending_set_use_overflow, false);
		image_access_order = 0;
		bda_all = false;
		note_seen.clear(); // (before_merge: the next segment's own)
		open_journal_set.Clear();
		open_copy_sources.Clear();
	}

private:
	// Under before_merge: Note, and a range the open segment already noted in that list (list 0 written, 1 current, 2
	// texel syncs) is a repeat (false, as Note's own repeat: the sets beside the list already hold it). The key is the
	// range as noted; the list entry that holds it only grows (Note's extension) until the segment closes or a rollback
	// clears it. Exact: Before walks each list in order, and every call it makes (an obtain written, an ensure, a texel
	// sync, a BDA preparation) is idempotent for the same range when only the same list's other entries run between the
	// two calls (an obtain or ensure of another range may make or join a buffer, which copies the bytes it covers).
	bool NoteOnce(uint32_t list, std::vector<Range>& ranges, size_t sealed, uint64_t address, uint64_t size) {
		if (!before_merge || size == 0) return Note(ranges, sealed, address, size);
		if (!note_seen.insert({address, address + size, list}).second) return false;
		return Note(ranges, sealed, address, size);
	}
	// A range noted, merged into the open segment's last one when it extends it (draws mostly read consecutive
	// ranges); false when one of the open segment's last few covers it (a repeat only costs the commit a lookup).
	static bool Note(std::vector<Range>& ranges, size_t sealed, uint64_t address, uint64_t size) {
		if (size == 0) return false;
		if (ranges.size() > sealed && ranges.back().begin <= address && address <= ranges.back().end) {
			ranges.back().end = std::max(ranges.back().end, address + size);
			return true;
		}
		const auto first = std::max(sealed, ranges.size() - std::min<size_t>(ranges.size(), 8));
		if (std::any_of(ranges.begin() + static_cast<ptrdiff_t>(first), ranges.end(),
		                [&](const Range& r) { return r.begin <= address && address + size <= r.end; }))
			return false;
		ranges.push_back({address, address + size});
		return true;
	}
};

inline thread_local State* t_state = nullptr;
// The state pass's record of the command buffer it passes (KYTY_SPECULATE=4, CommandProcessor::SetStateOnly): the guest
// memory writes of its processor (journaled, not made; one it cannot tell: written) and the surfaces its compute clears
// clear (predicted). A speculation of a command buffer after it reads through it while it is not done.
inline thread_local State* t_record = nullptr;

// (KYTY_SPECULATE unset or 0: no speculation state on any thread. The global is read first, so mode 0's per-draw and
// per-packet callers read no thread-local, as the base.)
[[nodiscard]] inline bool On() noexcept {
	return kyty_local_speculate_mode.load(std::memory_order_relaxed) != 0;
}

[[nodiscard]] inline State* Current() noexcept {
	return On() ? t_state : nullptr;
}
[[nodiscard]] inline State* Record() noexcept {
	return On() ? t_record : nullptr;
}

// The table path's refusal of a draw whose pair (vertex and pixel table programs) is refused: one object (an inline
// constexpr array: one address in every translation unit), so a hole's reason is told by its pointer
// (spec_pair_refused_holes_n, Speculation::RunHole).
inline constexpr char TablePairRefusedText[] = "table: pair refused";
inline void Refuse(const char* why) noexcept {
	if (!On()) return;
	if (t_state != nullptr && t_state->refused == nullptr) t_state->refused = why;
}
// The speculation stops at the packet (not a hole).
inline void Stop(const char* why) noexcept {
	if (!On()) return;
	Refuse(why);
	if (t_state != nullptr) t_state->stop = true;
}
// (KYTY_FRAMEGEN, a translation thread other than the GPU thread's, at a G-buffer draw) whether to leave it to the GPU
// thread, whose normal way reads the frame's camera from it: a speculation's first one, which the commit runs as a hole
// (taking the camera when its frame has none yet), and every one on a thread without a speculation.
[[nodiscard]] inline bool LeaveCameraDraw() noexcept {
	auto* state = Current();
	return state == nullptr || !std::exchange(state->camera_left, true);
}

// The guest memory the command processor writes (labels): a wait on one is satisfied by work of the GPU queues, which
// the commit checks a speculation against (EffectsLog); one on memory only the CPU writes orders CPU writes the
// speculation cannot see (it stops there). The words by guest page (LabelPages::Set: a bit a word, nothing rehashed
// as it grows; a std::unordered_set rehashed every word under the mutex at each doubling, tens of ms past a million).
struct Labels {
	std::mutex      mutex;
	LabelPages::Set addresses;
};
inline Labels g_labels;
inline void   NoteLabel(uint64_t address) {
	  std::lock_guard lock(g_labels.mutex);
	  g_labels.addresses.Insert(address & ~uint64_t {3});
}
[[nodiscard]] inline bool IsLabel(uint64_t address) {
	std::lock_guard lock(g_labels.mutex);
	return g_labels.addresses.Contains(address & ~uint64_t {3});
}

// What the thread that commits is doing (its effects' source, for the commits' stop reasons): translating the normal
// way, running a hole, committing a speculation's segments.
enum class EffectSource : uint8_t { Normal, Hole, Commit };
inline thread_local EffectSource t_effect_source = EffectSource::Normal;
struct EffectSourceScope {
	explicit EffectSourceScope(EffectSource source) noexcept: saved(std::exchange(t_effect_source, source)) {}
	~EffectSourceScope() { t_effect_source = saved; }
	EffectSourceScope(const EffectSourceScope&)            = delete;
	EffectSourceScope& operator=(const EffectSourceScope&) = delete;
	EffectSource       saved;
};

// The log index (+ 1) of the latest effect over each 256-byte unit (4 KiB for host writes), and over each 4 MiB
// granule for writes larger than 1 MiB (KYTY_SPECULATE_STAMPS, on by default; Effects::Clear): a commit asks whether
// anything was written over what a segment read since it began by looking at the units it read, instead of adding every
// entry since to a range set and searching it for every read (commit bookkeeping was ~20% of the thread that commits,
// 10-31). A unit stamped since is a candidate only: EffectsLog::FirstWriteOver decides. The thread that commits alone
// writes and reads it.
template <uint64_t UnitBits>
struct WriteStamps {
	static constexpr uint64_t GranuleBits  = 22; // (4 MiB a leaf)
	static constexpr uint64_t BlockBits    = 16; // (64 KiB: writes over MidWrite are stamped by block)
	static constexpr uint64_t LeafBits     = GranuleBits - UnitBits;
	static constexpr uint64_t AddressLimit = uint64_t {1} << 40u;
	static constexpr uint64_t BigWrite     = uint64_t {1} << 20u;
	static constexpr uint64_t MidWrite     = uint64_t {1} << 14u;
	struct Leaf {
		std::array<uint64_t, size_t {1} << LeafBits>                     units {};
		std::array<uint64_t, size_t {1} << (GranuleBits - BlockBits)> blocks {};
	};
	struct Granule {
		uint64_t              coarse = 0; // (a big write over some of it)
		uint64_t              latest = 0; // (the latest stamp in it: a granule not written since is passed whole)
		std::unique_ptr<Leaf> leaf;
	};
	std::vector<Granule> granules = std::vector<Granule>(AddressLimit >> GranuleBits);
	std::vector<uint32_t> leafed; // the granules with a leaf (KYTY_SPEC_STAMP_TRIM)
	// KYTY_SPEC_LEAF_POOL (a capacity: leaves kept ready, default 32 for each of the log's two stamp sets; 0: none): a
	// granule's first stamp made its leaf on the thread that commits, a new 128 KiB (8.5 KiB for host stamps) zero-filled
	// there, and the fill faulted in its fresh pages (33): ~3 ms of the GPU thread in an area crossing's long frame, one
	// leaf for each 4 MiB granule its new resources were written to. A speculation's thread now makes them ahead (Refill:
	// Speculation::AheadRun, before it waits for work), allocated and zero-filled there, and TakeLeaf takes a ready one.
	// None ready, or the pool's lock held at that moment: the leaf is made in place as before. The thread that commits
	// never waits for the pool. A leaf KYTY_SPEC_STAMP_TRIM frees goes back to the pool while it has room (zeroed by the
	// next Refill), else to the heap as before.
	[[nodiscard]] static uint32_t PoolCapacity() {
		static const uint32_t capacity = [] {
			const char* value = std::getenv("KYTY_SPEC_LEAF_POOL");
			return value != nullptr && *value != '\0' ? static_cast<uint32_t>(std::strtoul(value, nullptr, 10)) : 32u;
		}();
		return capacity;
	}
	std::mutex                         pool_mutex;
	std::vector<std::unique_ptr<Leaf>> pool_ready, pool_used; // (used: freed by a trim, to be zeroed)
	std::atomic<uint32_t>              pool_held {0};         // ready, used and being made (read without the lock)
	std::atomic<uint32_t>              pool_used_n {0};
	// (The thread that commits.) A leaf for a granule's first stamp: a ready one, else made here.
	[[nodiscard]] std::unique_ptr<Leaf> TakeLeaf() {
		std::unique_ptr<Leaf> leaf;
		if (pool_held.load(std::memory_order_relaxed) != 0) {
			std::unique_lock lock(pool_mutex, std::try_to_lock);
			if (lock.owns_lock() && !pool_ready.empty()) {
				leaf = std::move(pool_ready.back());
				pool_ready.pop_back();
				pool_held.fetch_sub(1, std::memory_order_relaxed);
			}
		}
		if (!leaf) leaf = std::make_unique<Leaf>();
		return leaf;
	}
	// Whether Refill has something to do (no lock).
	[[nodiscard]] bool PoolShort() const {
		return pool_used_n.load(std::memory_order_relaxed) != 0 || pool_held.load(std::memory_order_relaxed) < PoolCapacity();
	}
	// (A speculation's thread, outside m_mutex.) One leaf made ready: a trimmed one zeroed, else a new one made (its
	// pages faulted in here). False: the pool is full.
	bool Refill() {
		std::unique_ptr<Leaf> leaf;
		{
			std::lock_guard lock(pool_mutex);
			if (!pool_used.empty()) {
				leaf = std::move(pool_used.back());
				pool_used.pop_back();
				pool_used_n.fetch_sub(1, std::memory_order_relaxed);
			} else if (pool_held.load(std::memory_order_relaxed) >= PoolCapacity()) {
				return false;
			} else {
				pool_held.fetch_add(1, std::memory_order_relaxed); // (its place, while it is made)
			}
		}
		if (leaf) {
			leaf->units.fill(0);
			leaf->blocks.fill(0);
		} else {
			leaf = std::make_unique<Leaf>();
		}
		std::lock_guard lock(pool_mutex);
		pool_ready.push_back(std::move(leaf));
		return true;
	}
	// KYTY_SPEC_STAMP_TRIM: the leaves of granules not written since `from` freed (a granule whose latest stamp is
	// `from` or older is passed whole by every question asked from `from` on; a write made later makes its leaf
	// again). Back to the pool while it has room and its lock is free, else to the heap.
	void FreeLeavesBefore(uint64_t from) {
		const auto       capacity = PoolCapacity();
		std::unique_lock lock(pool_mutex, std::defer_lock);
		if (capacity != 0) (void)lock.try_lock();
		std::erase_if(leafed, [&](uint32_t g) {
			auto& granule = granules[g];
			if (granule.latest > from) return false;
			if (lock.owns_lock() && pool_held.load(std::memory_order_relaxed) < capacity) {
				pool_used.push_back(std::move(granule.leaf));
				pool_held.fetch_add(1, std::memory_order_relaxed);
				pool_used_n.fetch_add(1, std::memory_order_relaxed);
				if (pool_held.load(std::memory_order_relaxed) >= capacity) lock.unlock(); // (full: the rest to the heap)
			} else {
				granule.leaf.reset();
			}
			return true;
		});
	}
	// (A write of 16 KiB to 1 MiB stamps its 64 KiB blocks, one over 1 MiB its granules: at most 64 stores a write.
	// Every unit cost ~1.5 ms a frame of the render thread for the async queue's culling buffers, 10-31.)
	void Stamp(uint64_t address, uint64_t size, uint64_t stamp) {
		if (size == 0 || address >= AddressLimit) return;
		const auto end = std::min(address + size, AddressLimit);
		if (end - address > BigWrite) {
			for (auto g = address >> GranuleBits, last = (end - 1) >> GranuleBits; g <= last; ++g)
				granules[g].coarse = granules[g].latest = stamp;
			return;
		}
		const bool by_block = end - address > MidWrite;
		const auto bits     = by_block ? BlockBits : UnitBits;
		for (auto at = address >> bits, last = (end - 1) >> bits; at <= last; ++at) {
			auto& granule = granules[(at << bits) >> GranuleBits];
			if (!granule.leaf) {
				granule.leaf = TakeLeaf(); // (KYTY_SPEC_LEAF_POOL)
				leafed.push_back(static_cast<uint32_t>((at << bits) >> GranuleBits));
			}
			if (by_block) granule.leaf->blocks[at & ((uint64_t {1} << (GranuleBits - BlockBits)) - 1)] = stamp;
			else granule.leaf->units[at & ((uint64_t {1} << LeafBits) - 1)] = stamp;
			granule.latest = stamp;
		}
	}
	// KYTY_SPEC_LOG_FLAT: Stamp's stores, one fill a granule: the same units or blocks, the same coarse and latest, the
	// same leaves taken in the same order (a write of at most BigWrite is in one granule or two).
	void StampRuns(uint64_t address, uint64_t size, uint64_t stamp) {
		if (size == 0 || address >= AddressLimit) return;
		const auto end = std::min(address + size, AddressLimit);
		if (end - address > BigWrite) {
			for (auto g = address >> GranuleBits, last = (end - 1) >> GranuleBits; g <= last; ++g)
				granules[g].coarse = granules[g].latest = stamp;
			return;
		}
		const bool by_block = end - address > MidWrite;
		const auto bits     = by_block ? BlockBits : UnitBits;
		const auto shift    = GranuleBits - bits; // (a granule's units, or blocks, as a power of two)
		for (auto at = address >> bits, stop = ((end - 1) >> bits) + 1; at < stop;) {
			const auto g       = at >> shift;
			const auto to      = std::min(stop, (g + 1) << shift);
			auto&      granule = granules[g];
			if (!granule.leaf) {
				granule.leaf = TakeLeaf(); // (KYTY_SPEC_LEAF_POOL)
				leafed.push_back(static_cast<uint32_t>(g));
			}
			auto* const slots = by_block ? granule.leaf->blocks.data() : granule.leaf->units.data();
			const auto  first = at - (g << shift);
			std::fill(slots + first, slots + first + (to - at), stamp);
			granule.latest = stamp;
			at             = to;
		}
	}
	// Whether an effect logged at index `from` or later may be over [address, address + size).
	[[nodiscard]] bool MaybeSince(uint64_t address, uint64_t size, uint64_t from) const {
		if (size == 0) return false;
		if (address >= AddressLimit || address + size > AddressLimit) return true;
		const auto last = (address + size - 1) >> UnitBits;
		for (auto unit = address >> UnitBits; unit <= last;) {
			const auto& granule = granules[unit >> LeafBits];
			if (granule.latest <= from) { // (nothing in the granule since: to the next one)
				unit = ((unit >> LeafBits) + 1) << LeafBits;
				continue;
			}
			if (granule.coarse > from) return true;
			if (granule.leaf) {
				const auto& leaf = *granule.leaf;
				if (leaf.units[unit & ((uint64_t {1} << LeafBits) - 1)] > from) return true;
				if (leaf.blocks[((unit << UnitBits) >> BlockBits) & ((uint64_t {1} << (GranuleBits - BlockBits)) - 1)] > from)
					return true;
			}
			++unit;
		}
		return false;
	}
	// The latest stamp over [address, address + size) later than `from` (0: none). (KYTY_SPEC_WALK_FROM_STAMP)
	[[nodiscard]] uint64_t LatestSince(uint64_t address, uint64_t size, uint64_t from) const {
		if (size == 0 || address >= AddressLimit || address + size > AddressLimit) return 0;
		uint64_t   latest = 0;
		const auto last   = (address + size - 1) >> UnitBits;
		for (auto unit = address >> UnitBits; unit <= last;) {
			const auto& granule = granules[unit >> LeafBits];
			if (granule.latest <= from) {
				unit = ((unit >> LeafBits) + 1) << LeafBits;
				continue;
			}
			if (granule.coarse > from) latest = std::max(latest, granule.coarse);
			if (granule.leaf) {
				const auto& leaf  = *granule.leaf;
				const auto  stamp = leaf.units[unit & ((uint64_t {1} << LeafBits) - 1)];
				const auto  block = leaf.blocks[((unit << UnitBits) >> BlockBits) & ((uint64_t {1} << (GranuleBits - BlockBits)) - 1)];
				if (stamp > from) latest = std::max(latest, stamp);
				if (block > from) latest = std::max(latest, block);
			}
			++unit;
		}
		return latest;
	}
};

// What the translation of the thread that commits does (the normal translation, holes) that a speculation translated
// before it must see, in order (each speculation is checked against what was logged since it began): the ranges its
// GPU work writes, the guest memory it writes on the CPU (the processor's writes, copies, fills), the descriptor sets
// it retires.
// Under KYTY_SPECULATE=4, ObtainBuffer can skip the effects note at a write memo hit (NoteGpuWriteRepeat)
// when the slot's last entry P has the same range, source and logs, P still stands in each log, and no
// translation has sampled a log's end since P.
//
// EXACT. Say R is the entry not made, p < q the two positions.
// 1. Who holds a position. A translation's effects_from (Translate, the one sample of End between the counts below)
//    and what is derived from it (Effects::next from its Clear, DropBefore's and the trim's bound: such a sample, or
//    the log's end then). A late read's `since` is sampled anywhere, but FirstWriteOver(since) is asked only once
//    FirstGpuWriteOver(effects_from) found nothing over the same read: with P or R there it is not reached.
// 2. No effects_from is in (p, q]. Translate counts begun (an RMW), samples End, counts sampled. P's slot keeps
//    `sampled` as read (acquire) before P's end store: each translation in it sampled before that store, p or less.
//    R's test is an RMW on begun, fetch_add(0), and R is skipped only when it returns P's `sampled`. begun's RMWs have
//    one order:
//    - a count before the test's is in the value returned; as many are in P's `sampled`, and those all come before
//      it, so they are the same translations: p or less, each has P (and R, were it made);
//    - a count after the test's reads what the test's wrote or a later value, so it happens after the test, and with it
//      after every end store this thread made before: its sample is q or more, past P and every entry up to R's
//      place. It is today's translation that began after R's entry.
//    A load in the test's place does not give the second: an end store of an entry I between P and R may still be in
//    this thread's store buffer as the load completes; a count the load missed could then sample p + 1, under I and
//    past P, where the original walk would find R.
// 3. So a reader has P and R both at or after its position, or neither; and P, the earlier, is the same range and kind.
//    - FirstWriteOver, FirstGpuWriteOver, IndexedWalk: the first is never R (P is before it). The same answer.
//    - the stamps: a filter only, each MaybeSince followed by one of those walks, and P's stamps cover R's units at any
//      such position. `End() > from` likewise: P is there.
//    - WriteOverFromStamp: non-null just the same. The entry it names may be another one over the read than R, so the
//      stop's text (its kind and source) and spec_walk_direct may differ: counters and prints, no decision.
//    - ReadValuesHold, copy_written, JournalReadsMoved: whether a GPU write is there. P is.
//    - host writes (ForEachHostWriteOver, their stamps) and retired sets (Effects::Take) are never skipped and keep
//      their order among themselves; Take's unstamped range set holds P's range, which is R's.
//    - DropBefore: its bound is never in (p, q] (1, 2), and P still stands when R is skipped (p >= base): whatever
//      would keep R keeps P, also for a result it does not track (m_blocked).
// 4. Writers. The skip and P are ObtainBuffer's written notes alone, whoever calls: queue 1 in order, the holes (source
//    Hole), a commit's Before (source Commit: the committing result's own log takes them too, and it has both or
//    neither as any reader). A commit's host notes (After's labels and copies), the holes' other notes, images' notes
//    and retired sets between P and R are entries as today: none moves before or after another.
// All translations count around the sample of their log's end in mode 4.
alignas(64) inline std::atomic<uint64_t> g_effects_begun {0};
alignas(64) inline std::atomic<uint64_t> g_effects_sampled {0};
struct EffectsLog {
	enum class Kind : uint8_t { GpuWrite, HostWrite, RetiredSet };
	struct Entry {
		Kind         kind   = Kind::GpuWrite;
		EffectSource source = EffectSource::Normal;
		bool         q0_linear_copy = false;
		uint64_t     address = 0, size = 0; // a set: its handle
	};
	// KYTY_SPEC_LOG_FLAT=1 (1 under KYTY_SPECULATE=4, 0 otherwise; read once, at the first log: the containers do not
	// flip live): an Add of the same entry, stamps and index, cheaper (AddFlat): a ring for the deque, a table in front of
	// the index's map (index_lists), one fill a granule (WriteStamps::StampRuns). 0: the deque, the map and Stamp as they
	// were. Mode 0: no log is made (Speculation's m_log alone), so nothing of it is reached, the switch not even read.
	//
	// The ring. MSVC's deque keeps one element a block above 8 bytes, so a block for each of these 24-byte entries: each
	// its own allocation (made once, then reused), reached through the map at every push and read. The ring keeps 1024
	// entries a block and, as the deque, never moves one: a block is used again only once every entry in it was popped,
	// and growing moves the blocks' pointers alone. So an Entry* a reader holds (IndexedWalk's, FirstWriteOver's) stays
	// good across an Add. Nothing is cleared at a pop; a block is made at the high-water mark alone.
	struct EntryRing {
		static constexpr uint64_t BlockBits = 10, BlockEntries = uint64_t {1} << BlockBits;
		std::vector<std::unique_ptr<Entry[]>> blocks; // (a power of two of them, by an entry's count since the log began)
		uint64_t                              head = 0, tail = 0;
		[[nodiscard]] const Entry& operator[](uint64_t i) const noexcept {
			const auto at = head + i;
			return blocks[(at >> BlockBits) & (blocks.size() - 1)][at & (BlockEntries - 1)];
		}
		void push_back(const Entry& entry) {
			if ((tail & (BlockEntries - 1)) == 0) [[unlikely]] NextBlock();
			blocks[(tail >> BlockBits) & (blocks.size() - 1)][tail & (BlockEntries - 1)] = entry;
			++tail;
		}
		// (The tail enters a block: its slot free unless the head's block is `blocks.size()` behind; then all are live.)
		void NextBlock() {
			const auto next = tail >> BlockBits, first = head >> BlockBits;
			if (next - first >= blocks.size()) {
				std::vector<std::unique_ptr<Entry[]>> grown(std::max<size_t>(16, blocks.size() * 2));
				for (auto b = first; b < next; ++b) grown[b & (grown.size() - 1)] = std::move(blocks[b & (blocks.size() - 1)]);
				blocks = std::move(grown);
			}
			auto& block = blocks[next & (blocks.size() - 1)];
			if (!block) block = std::make_unique_for_overwrite<Entry[]>(BlockEntries);
		}
	};
	// The entries, base first: the deque, or the ring with the switch on. A deque's calls, so the readers read either.
	struct EntryList {
		[[nodiscard]] static bool FlatSwitch() {
			// (spec_log_flat, mode-toggle row {1, 0}: the first log is made with mode 4's table applied, ApplyTable(4)
			// before start_speculation; read here once, a later `set` does not reach it.)
			static const bool on = [] {
				const bool set =
				    LiveSwitch::Find("spec_log_flat", ModeToggle::Default("spec_log_flat")).load(std::memory_order_relaxed) != 0;
				if (set) std::printf("Effects log: flat (KYTY_SPEC_LOG_FLAT=1): the entries' ring, the index's table, stamp runs\n");
				return set;
			}();
			return on;
		}
		const bool        flat = FlatSwitch();
		std::deque<Entry> deque;
		EntryRing         ring;
		[[nodiscard]] uint64_t     size() const noexcept { return flat ? ring.tail - ring.head : deque.size(); }
		[[nodiscard]] bool         empty() const noexcept { return size() == 0; }
		[[nodiscard]] const Entry& operator[](uint64_t i) const noexcept { return flat ? ring[i] : deque[i]; }
		void                       push_back(const Entry& entry) { deque.push_back(entry); } // (off: Add's; on: AddFlat's ring)
		void                       pop_front() {
			if (flat) ++ring.head;
			else deque.pop_front();
		}
	};
	EntryList             entries;
	bool                  graphics_writer = false; // set by the GPU thread for the current submission
	// KYTY_SPEC_COMMIT_WALKS (live spec_commit_walks), sampled once per mode-4 submission slice.
	uint8_t               commit_walks_mode = 0;
	void SetCommitWalksMode(int64_t mode) noexcept {
		commit_walks_mode = mode == 1;
	}
	uint64_t              base = 0;  // the index of entries.front() since the log began
	std::atomic<uint64_t> end {0};   // entries since the log began (read where a speculation begins)
	[[nodiscard]] uint64_t End() const noexcept { return end.load(std::memory_order_acquire); }
	WriteStamps<8>         stamps;      // GPU and host writes
	WriteStamps<12>        host_stamps; // host writes
	// spec_log_index (under KYTY_SPECULATE=4 only, the mode read at each Add): per 4 MiB
	// granule, the ascending log indices of the
	// writes over it, so a walk visits the entries of the read's granules only, not every entry since `from` (the stamps'
	// false positives walked the whole log: 0.6-1.2 ms a frame of the late walk). `index_wide`: the writes over more than
	// 256 granules; `index_from`: the first index appended while indexing (UINT64_MAX: off). The thread that commits alone
	// appends and walks.
	static constexpr uint64_t IndexGranuleBits = 22, IndexWideGranules = 256;
	std::unordered_map<uint64_t, std::vector<uint64_t>> index;
	// KYTY_SPEC_LOG_FLAT (empty without it): by granule below AddressLimit, the list `index` holds for it, or null until
	// AddFlat first wants it. The map keeps the lists (its nodes never move; a granule above the table asks the map).
	// A slot is nulled when its list leaves the map (pruning or switching out of indexing), with the rest of the
	// table left intact. The pointers cover all granules because a dispatch's writes alternate granules. 2 MiB a log,
	// made with it (as each stamp set's 6 MiB of granules).
	std::vector<std::vector<uint64_t>*> index_lists = std::vector<std::vector<uint64_t>*>(
	    entries.flat ? WriteStamps<8>::AddressLimit >> IndexGranuleBits : 0);
	std::vector<uint64_t>                               index_wide;
	uint64_t                                            index_from = UINT64_MAX, index_pruned = 0;
	// (Under KYTY_SPECULATE=4, kept with `index`:) the indices of the RetiredSet entries, ascending, from index_from on, so
	// that a stamped Effects::Take visits those alone.
	std::vector<uint64_t> retired;
	[[nodiscard]] static int64_t IndexSwitch() {
		return kyty_local_speculate_mode.load(std::memory_order_relaxed) == 4 ? 1 : 0;
	}
	// KYTY_SPEC_LOG_FLAT: Add's entry, stamps, index lists and end, in Add's order.
	void AddFlat(Kind kind, uint64_t address, uint64_t size, bool q0_linear_copy) {
		const uint64_t at = base + (entries.ring.tail - entries.ring.head);
		if (IndexSwitch() != 0) {
			if (index_from == UINT64_MAX) index_from = at;
			if (kind == Kind::RetiredSet) {
				retired.push_back(at);
			} else if (size != 0) {
				const uint64_t g0 = address >> IndexGranuleBits, g1 = (address + size - 1) >> IndexGranuleBits;
				if (g1 - g0 >= IndexWideGranules) index_wide.push_back(at);
				else
					for (uint64_t g = g0; g <= g1; ++g) {
						if (g >= index_lists.size()) [[unlikely]] {
							index[g].push_back(at);
							continue;
						}
						auto*& list = index_lists[g];
						if (list == nullptr) [[unlikely]] list = &index[g];
						list->push_back(at);
					}
			}
		} else if (index_from != UINT64_MAX) {
			for (const auto& item: index) ForgetList(item.first);
			index_from = UINT64_MAX, index.clear(), index_wide.clear(), retired.clear();
		}
		if (kind != Kind::RetiredSet) stamps.StampRuns(address, size, at + 1);
		if (kind == Kind::HostWrite) host_stamps.StampRuns(address, size, at + 1);
		entries.ring.push_back({kind, t_effect_source, q0_linear_copy, address, size});
		end.store(at + 1, std::memory_order_release);
	}
	void ForgetList(uint64_t granule) noexcept {
		if (granule < index_lists.size()) index_lists[granule] = nullptr;
	}
	void                   Add(Kind kind, uint64_t address, uint64_t size, HostWriteKind host_kind = HostWriteKind::Other) {
		                  const bool q0_linear_copy = kind == Kind::HostWrite && graphics_writer &&
		                                              host_kind == HostWriteKind::LinearCopy;
		                  if (entries.flat) {
			                  return AddFlat(kind, address, size, q0_linear_copy);
		                  }
		                  if (IndexSwitch() != 0) {
			                  const uint64_t at = base + entries.size();
			                  if (index_from == UINT64_MAX) index_from = at;
			                  if (kind == Kind::RetiredSet) retired.push_back(at);
			                  if (kind != Kind::RetiredSet && size != 0) {
				                  const uint64_t g0 = address >> IndexGranuleBits, g1 = (address + size - 1) >> IndexGranuleBits;
				                  if (g1 - g0 >= IndexWideGranules) index_wide.push_back(at);
				                  else
					                  for (uint64_t g = g0; g <= g1; ++g) index[g].push_back(at);
			                  }
		                  } else if (index_from != UINT64_MAX) {
			                  index_from = UINT64_MAX, index.clear(), index_wide.clear(), retired.clear(); // (off: the next on starts afresh)
		                  }
		                  if (kind != Kind::RetiredSet) stamps.Stamp(address, size, base + entries.size() + 1);
		                  if (kind == Kind::HostWrite) host_stamps.Stamp(address, size, base + entries.size() + 1);
		                  entries.push_back({kind, t_effect_source, q0_linear_copy, address, size});
		                  end.store(base + entries.size(), std::memory_order_release);
	}
	// The log's number, never another's (the slots name logs by it).
	[[nodiscard]] static uint64_t NextId() noexcept {
		static std::atomic<uint64_t> last {0};
		return last.fetch_add(1, std::memory_order_relaxed) + 1;
	}
	const uint64_t id = NextId();
	// The first write logged from `from` on over the range (null: none).
	[[nodiscard]] const Entry* FirstWriteOver(uint64_t from, uint64_t address, uint64_t size) const {
		return WalkWriteOver<false>(from, address, size);
	}
	[[nodiscard]] const std::vector<uint64_t>* FindIndexList(uint64_t granule) const {
		if (granule < index_lists.size()) {
			return index_lists[granule];
		}
		const auto found = index.find(granule);
		return found == index.end() ? nullptr : &found->second;
	}
	// spec_log_index: the first entry from `from` on over the range (`gpu_only`: a GPU write), through the granules'
	// indices: in each granule the range touches, the first index >= max(from, base) over it, the smallest of those (the
	// linear walk's answer). (const Entry*)1 when the index cannot answer (off, entries from `from` on not all indexed, or a
	// range over more than 256 granules).
	template <bool UseTable>
	[[nodiscard]] const Entry* IndexedWalk(uint64_t from, uint64_t address, uint64_t size, bool gpu_only) const {
		const auto on = IndexSwitch();
		if (on == 0 || index_from == UINT64_MAX || from < index_from || size == 0) return reinterpret_cast<const Entry*>(1);
		const uint64_t g0 = address >> IndexGranuleBits, g1 = (address + size - 1) >> IndexGranuleBits;
		if (g1 - g0 >= IndexWideGranules) return reinterpret_cast<const Entry*>(1);
		const uint64_t first = std::max(from, base), end = base + entries.size();
		uint64_t       best = UINT64_MAX;
		const auto     over = [&](uint64_t i) {
			const auto& entry = entries[i - base];
			return (gpu_only ? entry.kind == Kind::GpuWrite : entry.kind != Kind::RetiredSet) && entry.address < address + size &&
			       address < entry.address + entry.size;
		};
		const auto scan = [&](const std::vector<uint64_t>& list) {
			for (auto it = std::lower_bound(list.begin(), list.end(), first); it != list.end() && *it < best && *it < end; ++it) {
				if (over(*it)) {
					best = *it;
					break;
				}
			}
		};
		for (uint64_t g = g0; g <= g1; ++g) {
			if constexpr (UseTable) {
				if (const auto* list = FindIndexList(g)) {
					scan(*list);
				}
			} else if (const auto found = index.find(g); found != index.end()) {
				scan(found->second);
			}
		}
		scan(index_wide);
		return best == UINT64_MAX ? nullptr : &entries[best - base];
	}
	// KYTY_SPEC_WALK_FROM_STAMP: a write logged from `from` on over the range: the one its latest stamp names when that
	// one is over it (the GPU and host stamps', `stamps`), else the first (FirstWriteOver). Null: none. `direct`: the
	// stamp's entry answered.
	[[nodiscard]] const Entry* WriteOverFromStamp(uint64_t from, uint64_t address, uint64_t size, bool& direct) const {
		direct = false;
		if (const auto latest = stamps.LatestSince(address, size, from); latest != 0) {
			const auto i = latest - 1;
			if (i >= std::max(from, base) && i < base + entries.size()) {
				const auto& entry = entries[i - base];
				if (entry.kind != Kind::RetiredSet && entry.address < address + size && address < entry.address + entry.size) {
					direct = true;
					return &entry;
				}
			}
		}
		return FirstWriteOver(from, address, size);
	}
	// The first GPU write logged from `from` on over the range (null: none).
	[[nodiscard]] const Entry* FirstGpuWriteOver(uint64_t from, uint64_t address, uint64_t size) const {
		return WalkWriteOver<true>(from, address, size);
	}
	template <bool GpuOnly, bool UseTable = false>
	[[nodiscard]] const Entry* ExactWriteOver(uint64_t from, uint64_t address, uint64_t size) const {
		if (const auto* indexed = IndexedWalk<UseTable>(from, address, size, GpuOnly);
		    indexed != reinterpret_cast<const Entry*>(1)) {
			return indexed;
		}
		for (auto i = std::max(from, base); i < base + entries.size(); ++i) {
			const auto& entry = entries[i - base];
			if ((GpuOnly ? entry.kind == Kind::GpuWrite : entry.kind != Kind::RetiredSet) &&
			    entry.address < address + size && address < entry.address + entry.size) {
				return &entry;
			}
		}
		return nullptr;
	}
	template <bool GpuOnly>
	[[nodiscard]] const Entry* WalkWriteOver(uint64_t from, uint64_t address, uint64_t size) const {
		if (commit_walks_mode == 0) [[likely]] {
			return ExactWriteOver<GpuOnly>(from, address, size);
		}
		return ExactWriteOver<GpuOnly, true>(from, address, size);
	}
	struct HostWriteHit {
		uint64_t address, size;
	};
	template <typename F>
	bool EmitHostWrite(uint64_t at, uint64_t address, uint64_t read_end, const F& emit) const {
		const auto& entry = entries[at - base];
		if (entry.kind != Kind::HostWrite || entry.address >= read_end || address >= entry.address + entry.size) {
			return false;
		}
		const auto begin = std::max(address, entry.address), end = std::min(read_end, entry.address + entry.size);
		emit(HostWriteHit {begin, end - begin});
		return true;
	}
	// Follow the live end as callbacks append. A callback that advances base can also retire IDs.
	template <typename F>
	void WalkHostWritesScan(uint64_t next, uint64_t address, uint64_t read_end, const F& emit) const {
		while (next < base + entries.size()) {
			if (EmitHostWrite(next++, address, read_end, emit)) {
				next = std::max(next, base);
			}
		}
	}
	template <typename F>
	void WalkHostIndex(uint64_t& next, uint64_t last, uint64_t address, uint64_t read_end, uint64_t first_granule,
	                       uint64_t last_granule, const F& emit) const {
		struct Cursor {
			const std::vector<uint64_t>* list;
			size_t offset;
		};
		std::array<Cursor, IndexWideGranules + 1> heap;
		auto* tail = heap.data();
		const auto later = [](const Cursor& a, const Cursor& b) { return (*a.list)[a.offset] > (*b.list)[b.offset]; };
		const auto open = [&](const std::vector<uint64_t>& list) {
			const auto it = std::lower_bound(list.begin(), list.end(), next);
			if (it == list.end() || *it >= last) {
				return;
			}
			*tail++ = {&list, static_cast<size_t>(it - list.begin())};
			std::push_heap(heap.data(), tail, later);
		};
		for (auto granule = first_granule; granule <= last_granule; ++granule) {
			if (const auto* list = FindIndexList(granule)) {
				open(*list);
			}
		}
		open(index_wide);

		const auto indexed_base = base, indexed_from = index_from;
		while (tail != heap.data()) {
			std::pop_heap(heap.data(), tail, later);
			auto& cursor = *--tail;
			const auto at = (*cursor.list)[cursor.offset++];
			if (at >= next) { // A write can occur in several lists.
				next = at + 1;
				if (EmitHostWrite(at, address, read_end, emit) &&
				    (base + entries.size() != last || base != indexed_base || index_from != indexed_from)) {
					return;
				}
			}
			if (cursor.offset < cursor.list->size() && (*cursor.list)[cursor.offset] < last) {
				std::push_heap(heap.data(), ++tail, later);
			}
		}
		next = last;
	}
	template <typename F>
	void CommitWalkHostWrites(uint64_t next, uint64_t address, uint64_t read_end, const F& emit) const {
		const auto first_granule = address >> IndexGranuleBits, last_granule = (read_end - 1) >> IndexGranuleBits;
		for (auto last = base + entries.size(); next < last; last = base + entries.size()) {
			// NoteHostWrite skips empty writes, so every host write in the covered suffix is in the index.
			if (next < index_from || read_end <= address || last_granule - first_granule >= IndexWideGranules) {
				WalkHostWritesScan(next, address, read_end, emit);
				return;
			}
			WalkHostIndex(next, last, address, read_end, first_granule, last_granule, emit);
			// Callbacks can grow or trim the log. Reopen from the next surviving ID.
			next = std::max(next, base);
		}
	}
	// Each host write logged from `from` on over the range, clipped to it.
	template <typename F>
	void ForEachHostWriteOver(uint64_t from, uint64_t address, uint64_t size, F&& f) const {
		if (!host_stamps.MaybeSince(address, size, from)) {
			return;
		}
		if (commit_walks_mode != 0) [[unlikely]] {
			CommitWalkHostWrites(std::max(from, base), address, address + size,
			                     [&](const HostWriteHit& hit) { f(hit.address, hit.size); });
			return;
		}
		const auto read_end   = address + size;
		const auto granule    = address >> IndexGranuleBits;
		auto       serial     = std::max(from, base);
		const auto visit = [&](uint64_t i) {
			const auto& entry = entries[i - base];
			if (entry.kind != Kind::HostWrite || entry.address >= read_end || address >= entry.address + entry.size) {
				return false;
			}
			const auto begin = std::max(address, entry.address), end = std::min(read_end, entry.address + entry.size);
			f(begin, end - begin);
			return true;
		};

		// Every host write logged by NoteHostWrite is nonempty. For a read within one granule, its overlapping
		// writes are in either that granule's list or index_wide, in log order within each list.
		if (read_end > address && granule == ((read_end - 1) >> IndexGranuleBits) &&
		    serial < base + entries.size() && serial >= index_from && IndexSwitch() != 0) {
			const auto find_bucket = [&]() -> const std::vector<uint64_t>* {
				if (granule < index_lists.size()) {
					return index_lists[granule];
				}
				const auto found = index.find(granule);
				return found == index.end() ? nullptr : &found->second;
			};
			const auto first_in = [serial](const std::vector<uint64_t>& list) {
				return static_cast<size_t>(std::lower_bound(list.begin(), list.end(), serial) - list.begin());
			};
			const auto indexed_base = base, indexed_from = index_from;
			const auto* bucket = find_bucket();
			const auto bucket_first = bucket != nullptr ? first_in(*bucket) : 0;
			const auto wide_first   = first_in(index_wide);
			auto bucket_next = bucket_first, wide_next = wide_first;
			for (;;) {
				const auto bucket_at = bucket != nullptr && bucket_next < bucket->size() ? (*bucket)[bucket_next] : UINT64_MAX;
				const auto wide_at   = wide_next < index_wide.size() ? index_wide[wide_next] : UINT64_MAX;
				const auto i         = std::min(bucket_at, wide_at);
				if (i == UINT64_MAX) {
					serial = base + entries.size();
					break;
				}
				if (bucket_at < wide_at) {
					++bucket_next;
				} else {
					++wide_next;
				}
				serial = i + 1;
				if (visit(i)) {
					// Offsets survive appends, including vector growth. A wide write's callback can create the
					// bucket; if the log was trimmed or the index cleared, continue by serial in the full scan.
					if (base != indexed_base || index_from != indexed_from) {
						break;
					}
					if (bucket == nullptr) {
						bucket = find_bucket();
					}
				}
			}
		}

		serial = std::max(serial, base);
		for (; serial < base + entries.size(); ++serial) {
			visit(serial);
		}
	}
	// What no speculation began before.
	void DropBefore(uint64_t drop) {
		while (base < drop && !entries.empty()) {
			entries.pop_front();
			++base;
		}
		// (The dropped entries' RetiredSet indices out.)
		if (!retired.empty() && retired.front() < base)
			retired.erase(retired.begin(), std::lower_bound(retired.begin(), retired.end(), base));
		// (spec_log_index: the dropped indices out of the granules' lists, now and then.)
		if (index_from != UINT64_MAX && base >= index_pruned + 4096) {
			index_pruned = base;
			for (auto it = index.begin(); it != index.end();) {
				auto& list = it->second;
				list.erase(list.begin(), std::lower_bound(list.begin(), list.end(), base));
				if (entries.flat && list.empty()) ForgetList(it->first);
				it = list.empty() ? index.erase(it) : std::next(it);
			}
			index_wide.erase(index_wide.begin(), std::lower_bound(index_wide.begin(), index_wide.end(), base));
		}
	}
};
// The log's entries since a speculation began, as its commit checks them.
struct Effects {
	RangeSet              gpu_writes, host_writes;
	std::vector<uint64_t> retired_sets;
	uint64_t              next = 0; // the log's next entry to take
	bool                  stamped = false; // (writes looked up in the log's stamps, not gathered here)
	void                  Clear(uint64_t from) {
		// (KYTY_SPECULATE_STAMPS, live: `set speculate_stamps 0` gathers GPU writes in a range set as before.)
		static auto& on = LiveSwitch::Find("speculate_stamps", 1);
		stamped = on.load(std::memory_order_relaxed) != 0;
		gpu_writes.Clear();
		host_writes.Clear();
		retired_sets.clear();
		next = from;
	}
	void Take(const EffectsLog& log) {
		// (Under KYTY_SPECULATE=4) Stamped, a Take keeps only the RetiredSet entries (the writes are looked up in the stamps):
		// when the log's index covers where this walk starts (every Add from index_from on appended its RetiredSet index),
		// those entries alone, through it, in log order: the same list the walk below makes, and `next` where it ends.
		if (const uint64_t from = std::max(next, log.base), end = log.base + log.entries.size();
		    stamped && log.index_from != UINT64_MAX && from >= log.index_from) {
			for (auto it = std::lower_bound(log.retired.begin(), log.retired.end(), from); it != log.retired.end() && *it < end; ++it)
				retired_sets.push_back(log.entries[*it - log.base].address);
			next = std::max(from, end);
			return;
		}
		for (next = std::max(next, log.base); next < log.base + log.entries.size(); ++next) {
			const auto& entry = log.entries[next - log.base];
			switch (entry.kind) {
				case EffectsLog::Kind::GpuWrite:
					if (!stamped) gpu_writes.Add(entry.address, entry.size);
					break;
				case EffectsLog::Kind::HostWrite:
					if (!stamped) host_writes.Add(entry.address, entry.size);
					break;
				case EffectsLog::Kind::RetiredSet: retired_sets.push_back(entry.address); break;
			}
		}
	}
};
inline thread_local EffectsLog* t_effects = nullptr;

// The speculation threads' packets (KYTY_SPECULATE=4): each thread's number while it translates one (its slot:
// t_packet_slot), 0 between translations. A buffer or image the thread that commits releases (unregistered: no later
// lookup finds it) is destroyed after the packets it may have been looked up in: PacketNow when it is released,
// WaitPacketPassed before it is destroyed.
inline constexpr size_t                                MaxPacketSlots = 13; // (the graphics queue's threads, then the compute lanes')
// (Each slot on its own cache line: every worker packet stores to its slot.)
struct alignas(64) PacketSlot {
	std::atomic<uint64_t> value {0};
};
inline std::array<PacketSlot, MaxPacketSlots>          g_packet {};
inline thread_local size_t                             t_packet_slot = 0;
inline thread_local uint64_t                           t_packets     = 0;
inline void EnterPacket() noexcept { g_packet[t_packet_slot].value.store(++t_packets, std::memory_order_seq_cst); }
inline void LeavePackets() noexcept { g_packet[t_packet_slot].value.store(0, std::memory_order_seq_cst); }
using PacketMarks = std::array<uint64_t, MaxPacketSlots>;
[[nodiscard]] inline PacketMarks PacketNow() noexcept {
	if (!On()) return {}; // (mode 0: no speculation thread, no packet; no fence)
	std::atomic_thread_fence(std::memory_order_seq_cst); // (after the release: a later packet does not find it)
	PacketMarks marks {};
	for (size_t i = 0; i < MaxPacketSlots; ++i) marks[i] = g_packet[i].value.load(std::memory_order_seq_cst);
	return marks;
}
// (Not waited for: the thread that releases may hold what a packet waits for. What a packet may still read waits in
// a list of the cache's, destroyed once the packets passed: BufferCache::EraseRetired, TextureCache::EraseRetired.)
[[nodiscard]] inline bool PacketsPassed(const PacketMarks& marks) noexcept {
	for (size_t i = 0; i < MaxPacketSlots; ++i)
		if (marks[i] != 0 && g_packet[i].value.load(std::memory_order_acquire) == marks[i]) return false;
	return true;
}

// (Mode 4's compute lanes share the graphics instance's log.)
inline thread_local EffectsLog* t_effects_async = nullptr;
// (KYTY_SPECULATE unset: no effects log on any thread, and the hot callers (ObtainBuffer's writes, the host writes)
// read a plain global instead of two thread-locals.)
extern "C" {
extern volatile std::atomic_uint32_t kyty_local_speculate_mode; // KYTY_SPECULATE (graphics/guest_gpu/speculation.cpp)
}
inline void NoteGpuWrite(uint64_t address, uint64_t size) {
	if (size == 0 || kyty_local_speculate_mode.load(std::memory_order_relaxed) == 0) return;
	if (t_effects != nullptr) t_effects->Add(EffectsLog::Kind::GpuWrite, address, size);
	if (t_effects_async != nullptr) t_effects_async->Add(EffectsLog::Kind::GpuWrite, address, size);
}
inline void NoteHostWrite(uint64_t address, uint64_t size, HostWriteKind kind = HostWriteKind::Other) {
	if (size == 0 || kyty_local_speculate_mode.load(std::memory_order_relaxed) == 0) return;
	if (t_effects != nullptr) {
		t_effects->Add(EffectsLog::Kind::HostWrite, address, size, kind);
	}
	if (t_effects_async != nullptr) {
		t_effects_async->Add(EffectsLog::Kind::HostWrite, address, size, kind);
	}
}
// Under KYTY_SPECULATE=4, ObtainBuffer's written note uses the slot of its write
// memo's. The logs' one writer's, the GPU thread's: no other thread has t_effects set.
inline constexpr size_t EffectsRepeatSlots = 4096;
inline void NoteGpuWriteRepeat(size_t slot_at, bool memo_hit, uint64_t address, uint64_t size) {
	if (size == 0 || kyty_local_speculate_mode.load(std::memory_order_relaxed) != 4) return NoteGpuWrite(address, size);
	// (The logs a note goes to: t_effects and t_effects_async, NoteGpuWrite's.)
	static constexpr size_t Logs = 2;
	struct Slot { // (64 bytes: P's range, its source and logs, `sampled` before its store, its position in each log)
		uint64_t address = 0, size = 0, key = 0, sampled = 0;
		std::array<uint64_t, Logs> at {};
		uint64_t pad[2] {};
	};
	thread_local std::unique_ptr<Slot[]> slots;
	static_assert(sizeof(Slot) == 64, "a slot a cache line");

	std::array<EffectsLog*, Logs> logs {};
	uint32_t                      count = 0;
	uint64_t key      = static_cast<uint64_t>(t_effect_source) + 1;
	bool     numbered = true;
	const auto take = [&](EffectsLog* log) {
		if (log == nullptr) return;
		numbered = numbered && log->id < (uint64_t {1} << 20u);
		key |= log->id << (4u + 20u * count);
		logs[count++] = log;
	};
	take(t_effects);
	take(t_effects_async);
	if (count == 0 || !numbered) return NoteGpuWrite(address, size);
	if (!slots) slots = std::make_unique<Slot[]>(EffectsRepeatSlots);

	auto& slot = slots[slot_at & (EffectsRepeatSlots - 1)];
	// (A memo hit alone is skipped; a miss's note becomes the slot's.)
	const bool same   = memo_hit && slot.address == address && slot.size == size && slot.key == key;
	bool       stands = same; // (P still in each log)
	for (uint32_t i = 0; i < count && stands; ++i) stands = slot.at[i] >= logs[i]->base;
	// (Before this write's end stores, should it become P.)
	const uint64_t sampled = g_effects_sampled.load(std::memory_order_acquire);
	std::array<uint64_t, Logs> at {};
	for (uint32_t i = 0; i < count; ++i) at[i] = logs[i]->base + logs[i]->entries.size();
	// (The last test, before any store of R: R's place in the order when it is skipped. An RMW, not a load:
	// the argument's 2. The load before it only spares the locked one where it would refuse.)
	const bool repeat = stands && g_effects_begun.load(std::memory_order_relaxed) == slot.sampled &&
	                    g_effects_begun.fetch_add(0, std::memory_order_seq_cst) == slot.sampled;
	if (!repeat) {
		NoteGpuWrite(address, size);
		slot.address = address, slot.size = size, slot.key = key, slot.sampled = sampled, slot.at = at;
	}
}
// The parts of a host write that change memory, in 16-byte granules: found before the write, logged after it
// (NoteHostWrite's order). A speculation that read only the rest reads the same bytes after the write: the game's
// copies rewrite tables of which a few words change (the culling chain's 720-byte descriptor table every frame), and
// the whole write logged stopped the commits of every translation that read a descriptor there. (A write over 64 KiB,
// or one that changes more than 16 parts, is logged whole.)
struct HostWriteParts {
	static constexpr uint64_t Granule = 16, MaxBytes = uint64_t {64} << 10u;
	std::array<std::pair<uint64_t, uint64_t>, 16> parts {};
	uint32_t count = 0;
	uint64_t address = 0, size = 0;
	bool     whole = true;
	// (`current`: where the destination's bytes are read when not at `dst` itself: its backing view, for a destination
	// whose guest mapping a write guard holds; a commit's guarded copy, speculation.cpp's GuardedCopy.)
	void Find(uint64_t dst, const void* src, uint64_t bytes, const void* current = nullptr) {
		// (KYTY_SPECULATE_WRITE_PARTS, live speculate_write_parts: 0 logs every write whole, as before.)
		static auto& on = LiveSwitch::Find("speculate_write_parts", 1);
		address = dst, size = bytes, count = 0;
		whole   = !On() || (t_effects == nullptr && t_effects_async == nullptr) || bytes > MaxBytes ||
		        on.load(std::memory_order_relaxed) == 0;
		if (whole) return;
		const auto* from = static_cast<const uint8_t*>(src);
		const auto* now  = current != nullptr ? static_cast<const uint8_t*>(current) : reinterpret_cast<const uint8_t*>(dst);
		for (uint64_t at = 0; at < bytes;) {
			const auto n = std::min(Granule - (dst + at) % Granule, bytes - at);
			if (std::memcmp(now + at, from + at, n) != 0) {
				if (count != 0 && parts[count - 1].first + parts[count - 1].second == dst + at) {
					parts[count - 1].second += n;
				} else if (count == parts.size()) {
					whole = true;
					return;
				} else {
					parts[count++] = {dst + at, n};
				}
			}
			at += n;
		}
	}
	void Note(HostWriteKind kind = HostWriteKind::Other) const;
};
inline void NoteRetiredSet(uint64_t set) {
	if (!On()) return;
	if (t_effects != nullptr) t_effects->Add(EffectsLog::Kind::RetiredSet, set, 0);
	if (t_effects_async != nullptr) t_effects_async->Add(EffectsLog::Kind::RetiredSet, set, 0);
}
inline void HostWriteParts::Note(HostWriteKind kind) const {
	if (whole) {
		return NoteHostWrite(address, size, kind);
	}
	for (uint32_t i = 0; i < count; ++i) NoteHostWrite(parts[i].first, parts[i].second, kind);
}

} // namespace Libs::Graphics::Spec
