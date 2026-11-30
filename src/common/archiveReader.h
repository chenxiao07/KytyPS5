#ifndef KYTY_COMMON_ARCHIVE_READER_H_
#define KYTY_COMMON_ARCHIVE_READER_H_

// Public read-only backend interface shared by every archive format.
// Moved out of archive.cpp so PKG and overlay backends can derive from it
// without duplicating the definition (ODR-safe single definition).

#include "common/file.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace Common {

class ArchiveReader {
public:
	struct Entry {
		uint64_t id;
		uint64_t size;
		bool     is_file;
	};

	// Reads on different lanes run in parallel (each lane its own stream and block cache), those on one lane in turn.
	static constexpr uint32_t Lanes = 4;

	ArchiveReader();
	virtual ~ArchiveReader() = default;
	virtual std::optional<Entry>        Find(std::string_view member)              = 0;
	virtual std::vector<File::DirEntry> List(std::string_view member)              = 0;
	virtual uint64_t Read(uint32_t lane, uint64_t id, uint64_t offset, uint32_t size,
	                      void* data) = 0;

	// Single-lane convenience for callers that do not shard reads (tests and metadata).
	uint64_t Read(uint64_t id, uint64_t offset, uint32_t size, void* data) {
		return Read(0, id, offset, size, data);
	}

	// Failure state for backends whose Read has no error channel.
	// ZArchive never sets an error (short reads stay short reads).
	// PKG backends set it only on genuine I/O/decode failures; callers snapshot
	// it per-handle so one handle never poisons others sharing a cached reader.
	[[nodiscard]] bool HasError() const;
	[[nodiscard]] std::string LastError() const;

protected:
	void SetError(std::string message);
	void ClearError();

private:
	class ErrorState;
	std::shared_ptr<ErrorState> m_error;
};

} // namespace Common

#endif /* KYTY_COMMON_ARCHIVE_READER_H_ */
