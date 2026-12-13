#include "graphics/presentation/window/hostInput.h"

#include "SDL_error.h"
#include "SDL_events.h"
#include "SDL_hints.h"
#include "SDL_keyboard.h"
#include "SDL_keycode.h"
#include "SDL_mouse.h"
#include "SDL_timer.h"
#include "SDL_video.h"
#include "common/assert.h"
#include "common/emulatorConfig.h"
#include "common/logging/log.h"
#include "libs/controller.h"
#include "loader/demonsSoulsMouseCamera.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Libs::Graphics {

namespace {

struct ControlInfo {
	std::string_view name;
	uint32_t         button   = 0;
	Controller::Axis axis     = Controller::Axis::AxisMax;
	bool             positive = false;
	float            touch_x  = 0.0f;
};

static constexpr std::array CONTROL_INFO = {
    ControlInfo {"L3", Controller::PAD_BUTTON_L3},
    ControlInfo {"R3", Controller::PAD_BUTTON_R3},
    ControlInfo {"Options", Controller::PAD_BUTTON_OPTIONS},
    ControlInfo {"Up", Controller::PAD_BUTTON_UP},
    ControlInfo {"Right", Controller::PAD_BUTTON_RIGHT},
    ControlInfo {"Down", Controller::PAD_BUTTON_DOWN},
    ControlInfo {"Left", Controller::PAD_BUTTON_LEFT},
    ControlInfo {"L2", Controller::PAD_BUTTON_L2},
    ControlInfo {"R2", Controller::PAD_BUTTON_R2},
    ControlInfo {"L1", Controller::PAD_BUTTON_L1},
    ControlInfo {"R1", Controller::PAD_BUTTON_R1},
    ControlInfo {"Triangle", Controller::PAD_BUTTON_TRIANGLE},
    ControlInfo {"Circle", Controller::PAD_BUTTON_CIRCLE},
    ControlInfo {"Cross", Controller::PAD_BUTTON_CROSS},
    ControlInfo {"Square", Controller::PAD_BUTTON_SQUARE},
    ControlInfo {"TouchPad", Controller::PAD_BUTTON_TOUCH_PAD, Controller::Axis::AxisMax, false,
                 0.25f},
    ControlInfo {"TouchPadRight", Controller::PAD_BUTTON_TOUCH_PAD, Controller::Axis::AxisMax,
                 false, 0.75f},
    ControlInfo {"LeftStickLeft", 0, Controller::Axis::LeftX, false},
    ControlInfo {"LeftStickRight", 0, Controller::Axis::LeftX, true},
    ControlInfo {"LeftStickUp", 0, Controller::Axis::LeftY, false},
    ControlInfo {"LeftStickDown", 0, Controller::Axis::LeftY, true},
    ControlInfo {"RightStickLeft", 0, Controller::Axis::RightX, false},
    ControlInfo {"RightStickRight", 0, Controller::Axis::RightX, true},
    ControlInfo {"RightStickUp", 0, Controller::Axis::RightY, false},
    ControlInfo {"RightStickDown", 0, Controller::Axis::RightY, true},
};

constexpr std::size_t INVALID_CONTROL = CONTROL_INFO.size();

// A key or a mouse input (a button, or a wheel notch).
struct Input {
	SDL_Keycode key          = SDLK_UNKNOWN;
	uint8_t     mouse_button = 0;

	[[nodiscard]] bool Valid() const { return key != SDLK_UNKNOWN || mouse_button != 0; }
	bool               operator==(const Input& other) const = default;
};

// A control's input, or a combo: `input` pressed while `first` is held (First+Second).
struct Binding {
	Input       first;
	Input       input;
	std::size_t control = INVALID_CONTROL;
};

constexpr int              MOUSE_POLL_INTERVAL_MS = 33;
constexpr std::string_view MOUSE_SENSITIVITY      = "MouseSensitivity=";
// The wheel's notches as mouse "buttons" (Mouse:WheelUp, Mouse:WheelDown; past SDL's buttons).
constexpr uint8_t MOUSE_WHEEL_UP   = 0xf0;
constexpr uint8_t MOUSE_WHEEL_DOWN = 0xf1;

bool IsWheel(const Input& input) {
	return input.mouse_button == MOUSE_WHEEL_UP || input.mouse_button == MOUSE_WHEEL_DOWN;
}

struct MouseJoystickState {
	bool     enabled   = false;
	bool     output    = false;
	uint64_t next_poll = 0;
	bool     automatic = false; // taken by the mouse's own use (KYTY_MOUSE_AUTO), not F7
	bool     suspended = false; // let go while a system dialog shows (it takes the cursor)
};

MouseJoystickState g_mouse;
bool               g_mouse_user_off = false; // F7 let the mouse go: no auto-grab until F7 again

// The click that takes the mouse (KYTY_MOUSE_AUTO) only takes it: it does not reach the game (an attack on R1) with its
// release (KYTY_MOUSE_SWALLOW_CLICK=0: it does).
static bool    g_swallow_next_down = false;
static uint8_t g_swallowed_button  = 0;

// The mouse camera at the game's pad reads (KYTY_MOUSE_READ_SYNC=0: the stick set every MOUSE_POLL_INTERVAL_MS as
// before): the motion since the game's last read turns into the stick it reads, so each frame the game gets the mouse's
// motion of that frame, not of a 33 ms window two frames share. Motion past full deflection carries over to the next
// reads (at most MOUSE_CARRY_READS reads' worth), so a fast flick turns as far as the mouse went.
static std::atomic<int>  g_read_dx {0}, g_read_dy {0}; // counts since the last read (the event thread adds)
static std::atomic<bool> g_read_active {false};        // the camera has the mouse, focused, no system dialog
struct MouseReadState {
	double   carry_x = 0, carry_y = 0;
	uint64_t last_ns = 0;
	int      out_x = 128, out_y = 128;
};
static MouseReadState g_mouse_read; // the game's reading thread's (under the controller's lock)
constexpr double MOUSE_READ_MIN_MS  = 4.0;  // a second read within this long gets the first's stick
constexpr double MOUSE_READ_MAX_MS  = 50.0; // a longer gap counts as this long (a load, a pause)
constexpr double MOUSE_CARRY_READS  = 3.0;

static bool MouseReadSync() {
	static const bool sync = [] {
		const char* value = std::getenv("KYTY_MOUSE_READ_SYNC");
		return value == nullptr || std::string_view(value) != "0";
	}();
	return sync;
}

static bool MouseSwallowClick() {
	static const bool swallow = [] {
		const char* value = std::getenv("KYTY_MOUSE_SWALLOW_CLICK");
		return value == nullptr || std::string_view(value) != "0";
	}();
	return swallow;
}

// The mouse's use that takes it as the camera (KYTY_MOUSE_AUTO): this much motion within the window...
constexpr int      MOUSE_AUTO_MIN_MOVE  = 8;   // pixels (|x| + |y|), so a mouse resting on the desk does not
constexpr uint64_t MOUSE_AUTO_WINDOW_MS = 250; // ...within this long
static int         g_auto_motion        = 0;
static uint64_t    g_auto_motion_start  = 0;

std::size_t ControlFromName(std::string_view name) {
	const auto info = std::find_if(CONTROL_INFO.begin(), CONTROL_INFO.end(),
	                               [name](const auto& item) { return item.name == name; });
	return static_cast<std::size_t>(std::distance(CONTROL_INFO.begin(), info));
}

SDL_Keycode NormalizeKey(SDL_Keycode key) {
	switch (key) {
		case SDLK_RSHIFT: return SDLK_LSHIFT;
		case SDLK_RCTRL: return SDLK_LCTRL;
		case SDLK_RALT: return SDLK_LALT;
		case SDLK_RGUI: return SDLK_LGUI;
		default: return key;
	}
}

// A key by its SDL name ("Left Shift"; case does not matter), or by that name without its spaces ("LeftShift") or a
// usual short one (Spacebar, Esc, Enter, Shift, Ctrl, Alt, LShift, RCtrl...): issue #91's list used those.
SDL_Keycode KeyFromName(std::string_view name) {
	if (const auto key = SDL_GetKeyFromName(std::string(name).c_str()); key != SDLK_UNKNOWN) {
		return key;
	}
	std::string compact;
	for (const char c: name) {
		if (c != ' ' && c != '_' && c != '-') {
			compact += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
		}
	}
	static constexpr std::array aliases = {
	    std::pair {std::string_view("spacebar"), SDLK_SPACE},     std::pair {std::string_view("esc"), SDLK_ESCAPE},
	    std::pair {std::string_view("enter"), SDLK_RETURN},       std::pair {std::string_view("shift"), SDLK_LSHIFT},
	    std::pair {std::string_view("leftshift"), SDLK_LSHIFT},   std::pair {std::string_view("lshift"), SDLK_LSHIFT},
	    std::pair {std::string_view("rightshift"), SDLK_RSHIFT},  std::pair {std::string_view("rshift"), SDLK_RSHIFT},
	    std::pair {std::string_view("ctrl"), SDLK_LCTRL},         std::pair {std::string_view("control"), SDLK_LCTRL},
	    std::pair {std::string_view("leftctrl"), SDLK_LCTRL},     std::pair {std::string_view("lctrl"), SDLK_LCTRL},
	    std::pair {std::string_view("leftcontrol"), SDLK_LCTRL},  std::pair {std::string_view("rightctrl"), SDLK_RCTRL},
	    std::pair {std::string_view("rctrl"), SDLK_RCTRL},        std::pair {std::string_view("rightcontrol"), SDLK_RCTRL},
	    std::pair {std::string_view("alt"), SDLK_LALT},           std::pair {std::string_view("leftalt"), SDLK_LALT},
	    std::pair {std::string_view("lalt"), SDLK_LALT},          std::pair {std::string_view("rightalt"), SDLK_RALT},
	    std::pair {std::string_view("ralt"), SDLK_RALT},
	};
	const auto alias = std::find_if(aliases.begin(), aliases.end(),
	                                [&compact](const auto& item) { return item.first == compact; });
	return alias != aliases.end() ? alias->second : SDL_GetKeyFromName(compact.c_str());
}

uint8_t MouseButtonFromName(std::string_view name) {
	static constexpr std::array buttons = {
	    std::pair {std::string_view("Mouse:Left"), uint8_t {SDL_BUTTON_LEFT}},
	    std::pair {std::string_view("Mouse:Middle"), uint8_t {SDL_BUTTON_MIDDLE}},
	    std::pair {std::string_view("Mouse:Right"), uint8_t {SDL_BUTTON_RIGHT}},
	    std::pair {std::string_view("Mouse:X1"), uint8_t {SDL_BUTTON_X1}},
	    std::pair {std::string_view("Mouse:X2"), uint8_t {SDL_BUTTON_X2}},
	    std::pair {std::string_view("Mouse:WheelUp"), MOUSE_WHEEL_UP},
	    std::pair {std::string_view("Mouse:WheelDown"), MOUSE_WHEEL_DOWN},
	};

	const auto button = std::find_if(buttons.begin(), buttons.end(),
	                                 [name](const auto& item) { return item.first == name; });
	return button != buttons.end() ? button->second : 0;
}

Input InputFromName(std::string_view name) {
	Input input;
	input.mouse_button = MouseButtonFromName(name);
	if (input.mouse_button == 0) {
		input.key = NormalizeKey(KeyFromName(name));
	}
	return input;
}

// One input, or a combo First+Second: split only at a '+' with an input on each side, so that a key named with one
// (SDL's "Keypad +") stays whole. The wheel is never a combo's first: a notch cannot be held.
void ParseInputs(std::string_view text, Binding& binding) {
	binding.input = InputFromName(text);
	for (auto plus = text.find('+'); !binding.input.Valid() && plus != std::string_view::npos;
	     plus = text.find('+', plus + 1)) {
		const auto first  = InputFromName(text.substr(0, plus));
		const auto second = InputFromName(text.substr(plus + 1));
		if (first.Valid() && second.Valid() && !(first == second) && !IsWheel(first)) {
			binding.first = first;
			binding.input = second;
		}
	}
}

// A control takes one key and one mouse input (Up=Up with Up=Mouse:WheelUp: both), a combo of its second's kind
// (R2=F with R2=Left Shift+Mouse:Left: both); and each key, mouse input or combo one control, a plain key and a combo
// ending in it being two.
bool Conflicts(const Binding& first, const Binding& second) {
	return (first.control == second.control && (first.input.mouse_button != 0) == (second.input.mouse_button != 0)) ||
	       (first.first == second.first && first.input == second.input);
}

class InputMap {
public:
	InputMap() {
		for (const auto& value: Config::GetKeymap()) {
			const std::string_view entry = value;
			if (entry.starts_with(MOUSE_SENSITIVITY)) {
				const float sensitivity =
				    std::strtof(value.c_str() + MOUSE_SENSITIVITY.size(), nullptr);
				m_mouse_sensitivity =
				    std::clamp(std::isfinite(sensitivity) ? sensitivity : 1.0f, 0.1f, 5.0f);
				continue;
			}
			const auto split = entry.find('=');

			Binding binding;
			if (split != std::string_view::npos) {
				binding.control = ControlFromName(entry.substr(0, split));
				ParseInputs(entry.substr(split + 1), binding);
			}

			// The emulator's own keys: F7 the mouse camera, F8 its overlay, F11 full screen (either side of a combo
			// too), Alt+Enter (either Enter) full screen too, which never comes here (window.cpp), and Alt+F4, which
			// SDL turns into closing the window. (Space pauses unless a mapping takes it, the Pause key then; the
			// system's dialogs see Esc first.)
			const auto own_key = [](const Input& input) {
				return input.key == SDLK_F7 || input.key == SDLK_F8 || input.key == SDLK_F11;
			};
			const bool reserved = own_key(binding.input) || own_key(binding.first) ||
			                      (binding.first.key == SDLK_LALT &&
			                       (binding.input.key == SDLK_RETURN || binding.input.key == SDLK_KP_ENTER ||
			                        binding.input.key == SDLK_F4));
			if (binding.control == INVALID_CONTROL || reserved || !binding.input.Valid()) {
				// (Skipped, not the end of the start-up: the other mappings still work.)
				std::printf("Input mapping skipped: %s (%s)\n", value.c_str(),
				            binding.control == INVALID_CONTROL ? "no such control"
				            : reserved                         ? "one of the emulator's own keys"
				                                               : "no such key or mouse button");
				continue;
			}
			Add(binding);
		}
	}
	[[nodiscard]] bool  Custom() const { return m_size != 0; }
	[[nodiscard]] float MouseSensitivity() const { return m_mouse_sensitivity; }
	// A mapping takes a mouse button or a wheel notch (alone or in a combo): the keymap plays with the mouse.
	[[nodiscard]] bool UsesMouse() const {
		return std::any_of(m_bindings.begin(), m_bindings.begin() + m_size, [](const auto& item) {
			return item.input.mouse_button != 0 || item.first.mouse_button != 0;
		});
	}

	// The control a press of `input` starts: a combo's whose first input `held` says is down (of two such, the one
	// given first), else its own.
	template <typename Held>
	[[nodiscard]] std::size_t Find(const Input& input, Held held) const {
		std::size_t own = INVALID_CONTROL;
		for (std::size_t index = 0; index < m_size; index++) {
			const auto& binding = m_bindings[index];
			if (!(binding.input == input)) {
				continue;
			}
			if (!binding.first.Valid()) {
				own = binding.control;
			} else if (held(binding.first)) {
				return binding.control;
			}
		}
		return own;
	}

	// The input is in a mapping, alone or in a combo.
	[[nodiscard]] bool Uses(const Input& input) const {
		return std::any_of(m_bindings.begin(), m_bindings.begin() + m_size, [&input](const auto& item) {
			return item.input == input || (item.first.Valid() && item.first == input);
		});
	}

private:
	// (In the order given, a later one in place of an earlier one it conflicts with.)
	void Add(const Binding& binding) {
		m_size = static_cast<std::size_t>(
		    std::remove_if(m_bindings.begin(), m_bindings.begin() + m_size,
		                   [&binding](const auto& item) { return Conflicts(item, binding); }) -
		    m_bindings.begin());
		EXIT_IF(m_size >= m_bindings.size());
		m_bindings[m_size++] = binding;
	}

	std::array<Binding, CONTROL_INFO.size() * 2> m_bindings {};
	std::size_t                              m_size              = 0;
	float                                    m_mouse_sensitivity = 1.0f;
};

const InputMap& GetInputMap() {
	static const InputMap map;
	return map;
}

void SetButton(uint32_t button, bool down) {
	if (button == Controller::PAD_BUTTON_L2) {
		Controller::SetAxis(Controller::HOST_INPUT_CONTROLLER_ID, Controller::Axis::TriggerLeft,
		                    down ? 255 : 0);
	} else if (button == Controller::PAD_BUTTON_R2) {
		Controller::SetAxis(Controller::HOST_INPUT_CONTROLLER_ID, Controller::Axis::TriggerRight,
		                    down ? 255 : 0);
	} else if (button != 0) {
		Controller::SetButton(Controller::HOST_INPUT_CONTROLLER_ID, button, down);
	}
}

void SetTouchPad(float x, bool down) {
	Controller::SetTouchPad(Controller::HOST_INPUT_CONTROLLER_ID, 0, down, x, 0.5f);
}

uint32_t DefaultKeyboardButton(int key_code) {
	switch (NormalizeKey(static_cast<SDL_Keycode>(key_code))) {
		case SDLK_UP: return Controller::PAD_BUTTON_UP;
		case SDLK_LEFT: return Controller::PAD_BUTTON_LEFT;
		case SDLK_DOWN: return Controller::PAD_BUTTON_DOWN;
		case SDLK_RIGHT: return Controller::PAD_BUTTON_RIGHT;
		case SDLK_j: return Controller::PAD_BUTTON_CROSS;
		case SDLK_i: return Controller::PAD_BUTTON_TRIANGLE;
		case SDLK_k: return Controller::PAD_BUTTON_SQUARE;
		case SDLK_l: return Controller::PAD_BUTTON_CIRCLE;
		case SDLK_q: return Controller::PAD_BUTTON_L1;
		case SDLK_e: return Controller::PAD_BUTTON_R1;
		case SDLK_LSHIFT: return Controller::PAD_BUTTON_L3;
		case SDLK_LCTRL: return Controller::PAD_BUTTON_R3;
		case SDLK_RETURN:
		case SDLK_RETURN2: return Controller::PAD_BUTTON_OPTIONS;
		default: return 0;
	}
}

struct StickKeys {
	bool left  = false;
	bool right = false;
	bool up    = false;
	bool down  = false;
};

void SetStickAxis(Controller::Axis axis, bool negative, bool positive) {
	int value = 128;
	if (negative && !positive) {
		value = 0;
	} else if (positive && !negative) {
		value = 255;
	}
	Controller::SetAxis(Controller::HOST_INPUT_CONTROLLER_ID, axis, value);
}

// Who holds a control: its key, its mouse input (a button or a wheel notch). It is up once neither does.
constexpr uint8_t FROM_KEY = 1, FROM_MOUSE = 2;

uint8_t Source(const Input& input) {
	return input.mouse_button != 0 ? FROM_MOUSE : FROM_KEY;
}

void SetControl(std::size_t control, bool down, uint8_t source) {
	if (control == INVALID_CONTROL) {
		return;
	}
	static std::array<uint8_t, CONTROL_INFO.size()> held {};
	held[control] = static_cast<uint8_t>(down ? held[control] | source : held[control] & ~source);
	down          = held[control] != 0;

	const auto& info = CONTROL_INFO[control];
	if (info.button == Controller::PAD_BUTTON_TOUCH_PAD) {
		SetTouchPad(info.touch_x, down);
		return;
	}
	if (info.button != 0) {
		SetButton(info.button, down);
		return;
	}

	struct AxisKeys {
		bool negative = false;
		bool positive = false;
	};
	static std::array<AxisKeys, 4> axes;

	const auto axis = static_cast<std::size_t>(info.axis);
	EXIT_IF(axis >= axes.size());
	if (info.positive) {
		axes[axis].positive = down;
	} else {
		axes[axis].negative = down;
	}
	SetStickAxis(info.axis, axes[axis].negative, axes[axis].positive);
}

// The inputs held down (keys and mouse buttons; a wheel notch is never held), each with the control its press started
// (INVALID_CONTROL none): its release lets go of that control, whatever the combo's first input did in between.
struct Press {
	Input       input;
	std::size_t control = INVALID_CONTROL;
};
std::vector<Press> g_pressed;

bool IsHeld(const Input& input) {
	return std::any_of(g_pressed.begin(), g_pressed.end(), [&input](const auto& item) { return item.input == input; });
}

void SetInput(const Input& input, bool down) {
	const auto& map    = GetInputMap();
	const auto  source = Source(input);
	const auto  press  = std::find_if(g_pressed.begin(), g_pressed.end(),
	                                  [&input](const auto& item) { return item.input == input; });
	if (down) {
		if (press != g_pressed.end()) {
			// (Down again without its release: the control it started.)
			SetControl(press->control, true, source);
			return;
		}
		const auto control = map.Find(input, IsHeld);
		g_pressed.push_back({input, control});
		SetControl(control, true, source);
	} else if (press != g_pressed.end()) {
		const auto control = press->control;
		g_pressed.erase(press);
		SetControl(control, false, source);
	} else {
		// (A release without its press, held before the window had the keyboard: its own control.)
		SetControl(map.Find(input, [](const Input&) { return false; }), false, source);
	}
}

void DefaultKeyboardInput(int key_code, bool down) {
	static StickKeys left;
	static StickKeys right;

	switch (NormalizeKey(static_cast<SDL_Keycode>(key_code))) {
		case SDLK_BACKSPACE: SetTouchPad(0.25f, down); return;
		case SDLK_TAB: SetTouchPad(0.75f, down); return;
		case SDLK_a:
			left.left = down;
			SetStickAxis(Controller::Axis::LeftX, left.left, left.right);
			return;
		case SDLK_d:
			left.right = down;
			SetStickAxis(Controller::Axis::LeftX, left.left, left.right);
			return;
		case SDLK_w:
			left.up = down;
			SetStickAxis(Controller::Axis::LeftY, left.up, left.down);
			return;
		case SDLK_s:
			left.down = down;
			SetStickAxis(Controller::Axis::LeftY, left.up, left.down);
			return;
		case SDLK_f:
			right.left = down;
			SetStickAxis(Controller::Axis::RightX, right.left, right.right);
			return;
		case SDLK_h:
			right.right = down;
			SetStickAxis(Controller::Axis::RightX, right.left, right.right);
			return;
		case SDLK_t:
			right.up = down;
			SetStickAxis(Controller::Axis::RightY, right.up, right.down);
			return;
		case SDLK_g:
			right.down = down;
			SetStickAxis(Controller::Axis::RightY, right.up, right.down);
			return;
		default: SetButton(DefaultKeyboardButton(key_code), down); return;
	}
}

void MouseToJoystick(int delta_x, int delta_y) {
	const double distance = std::hypot(delta_x, delta_y);
	const double scale =
	    std::clamp(distance * GetInputMap().MouseSensitivity() + 16.0, 64.0, 128.0) / distance;
	const auto map_axis = [scale](int delta) {
		return std::clamp(128 + static_cast<int>(std::lround(delta * scale)), 0, 255);
	};
	Controller::SetRightStick(Controller::HOST_INPUT_CONTROLLER_ID, map_axis(delta_x),
	                          map_axis(delta_y));
}

void CenterMouseStick() {
	if (!g_mouse.output) {
		return;
	}
	Controller::SetRightStick(Controller::HOST_INPUT_CONTROLLER_ID, 128, 128);
	g_mouse.output = false;
}

// MouseToJoystick's mapping at the game's read (MouseReadSync): the counts since the last read as the 33 ms window's
// equivalent (the same sensitivity and deflection, from the same speed), the counts past full deflection carried over.
bool MouseStickAtRead(int* x, int* y) {
	auto& state = g_mouse_read;
	if (!g_read_active.load(std::memory_order_acquire)) {
		state = {};
		return false;
	}
	const uint64_t now = static_cast<uint64_t>(
	    std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
	const double elapsed_ms = state.last_ns == 0 ? 1000.0 / 60.0 : static_cast<double>(now - state.last_ns) / 1e6;
	if (state.last_ns != 0 && elapsed_ms < MOUSE_READ_MIN_MS) {
		*x = state.out_x;
		*y = state.out_y;
		return true;
	}
	state.last_ns = now;

	const double counts_x = state.carry_x + g_read_dx.exchange(0, std::memory_order_acq_rel);
	const double counts_y = state.carry_y + g_read_dy.exchange(0, std::memory_order_acq_rel);
	const double distance = std::hypot(counts_x, counts_y);
	state.carry_x = state.carry_y = 0;
	if (distance < 0.5) {
		state.out_x = state.out_y = 128;
		*x = *y = 128;
		return true;
	}

	const double sensitivity = GetInputMap().MouseSensitivity();
	const double window      = static_cast<double>(MOUSE_POLL_INTERVAL_MS) / std::clamp(elapsed_ms, MOUSE_READ_MIN_MS, MOUSE_READ_MAX_MS);
	double       deflection  = distance * window * sensitivity + 16.0;
	if (deflection > 128.0) {
		// Full deflection takes (128 - 16) / sensitivity counts a window: the rest waits for the next reads.
		const double used  = (128.0 - 16.0) / sensitivity / window;
		const double carry = std::min(distance - used, used * MOUSE_CARRY_READS);
		state.carry_x      = counts_x / distance * carry;
		state.carry_y      = counts_y / distance * carry;
		deflection         = 128.0;
	}
	deflection = std::max(deflection, 64.0);
	const auto map_axis = [&](double counts) {
		return std::clamp(128 + static_cast<int>(std::lround(counts / distance * deflection)), 0, 255);
	};
	state.out_x = map_axis(counts_x);
	state.out_y = map_axis(counts_y);
	*x          = state.out_x;
	*y          = state.out_y;
	return true;
}

bool SetRelativeMouseMode(bool enabled) {
	if (SDL_SetRelativeMouseMode(enabled ? SDL_TRUE : SDL_FALSE) == 0) {
		return true;
	}
	LOGF("Mouse-to-joystick relative mode failed: %s\n", SDL_GetError());
	return false;
}
} // namespace

void HostInputInit() {
	GetInputMap();
	// The mouse camera's counts as the mouse sends them (KYTY_MOUSE_RAW=0: SDL's and the environment's settings): raw
	// input in relative mode (not the cursor warped back to the centre and its moves read), no scaling of the deltas by
	// the window or a speed factor, and not the system's pointer speed and acceleration curve. (SDL 2's defaults, set
	// here explicitly; an SDL_* environment variable still wins, SDL_MOUSE_RELATIVE_MODE_WARP=1 for a remote desktop.)
	const char* raw = std::getenv("KYTY_MOUSE_RAW");
	if (raw == nullptr || std::string_view(raw) != "0") {
		SDL_SetHint(SDL_HINT_MOUSE_RELATIVE_MODE_WARP, "0");
		SDL_SetHint(SDL_HINT_MOUSE_RELATIVE_SCALING, "0");
		SDL_SetHint(SDL_HINT_MOUSE_RELATIVE_SPEED_SCALE, "1");
		SDL_SetHint(SDL_HINT_MOUSE_RELATIVE_SYSTEM_SCALE, "0");
	}
	if (MouseReadSync()) {
		Controller::SetRightStickSource(MouseStickAtRead);
	}
}

// The Steam Deck build leaves the keyboard's default pad keys out (KYTY_DECK_KEYBOARD=1 keeps them): started outside
// Steam, Steam's desktop layout sends keys for the Deck's sticks and buttons on top of the controller itself (the arrow
// keys pressed the D-pad: the equipment changed while walking). A keymap's keys still count.
static bool DefaultKeysUsed() {
#if defined(KYTY_STEAM_DECK)
	static const bool used = [] {
		const char* value = std::getenv("KYTY_DECK_KEYBOARD");
		return value != nullptr && std::string_view(value) == "1";
	}();
	return used;
#else
	return true;
#endif
}

void HostInputKey(int key_code, bool down) {
	const auto& map = GetInputMap();
	if (map.Custom()) {
		SetInput(Input {NormalizeKey(static_cast<SDL_Keycode>(key_code))}, down);
	} else if (DefaultKeysUsed()) {
		DefaultKeyboardInput(key_code, down);
	}
}

bool HostInputMapsKey(int key_code) {
	const auto& map = GetInputMap();
	return map.Custom() && map.Uses(Input {NormalizeKey(static_cast<SDL_Keycode>(key_code))});
}

bool HostInputDefaultKeysUsed() {
	return DefaultKeysUsed();
}

void HostInputMouseButton(uint8_t mouse_button, bool down) {
	const auto& map = GetInputMap();
	if (down && g_swallow_next_down) {
		g_swallow_next_down = false;
		g_swallowed_button  = mouse_button;
		return;
	}
	if (!down && mouse_button != 0 && mouse_button == g_swallowed_button) {
		g_swallowed_button = 0;
		return;
	}
	if (map.Custom() && mouse_button != 0) {
		SetInput(Input {SDLK_UNKNOWN, mouse_button}, down);
	}
}

// The control a wheel notch presses (Mouse:WheelUp / Mouse:WheelDown): the wheel has no release, so each notch is a
// press of WHEEL_PRESS_MS, then WHEEL_GAP_MS up before the next (the game reads its pad once a frame: a shorter press
// could fall between two reads, and back to back two notches would be one press).
constexpr uint64_t WHEEL_PRESS_MS = 80, WHEEL_GAP_MS = 50;
constexpr int      WHEEL_QUEUED   = 3; // notches kept at most

struct WheelPulse {
	std::size_t control = INVALID_CONTROL;
	int         pending = 0;     // notches not pressed yet
	bool        down    = false; // pressed now
	uint64_t    until   = 0;     // the next change
};
static WheelPulse g_wheel;

// The wheel's control pressed or released when due; the ms until its next change (-1: none).
static int UpdateWheel(uint64_t now) {
	for (;;) {
		if (g_wheel.control == INVALID_CONTROL) return -1;
		if (now < g_wheel.until) return static_cast<int>(g_wheel.until - now);
		if (g_wheel.down) {
			SetControl(g_wheel.control, false, FROM_MOUSE);
			g_wheel.down  = false;
			g_wheel.until = now + WHEEL_GAP_MS;
		} else if (g_wheel.pending > 0) {
			SetControl(g_wheel.control, true, FROM_MOUSE);
			g_wheel.pending--;
			g_wheel.down  = true;
			g_wheel.until = now + WHEEL_PRESS_MS;
		} else {
			g_wheel = {};
		}
	}
}

void HostInputMouseWheel(int notches) {
	const auto& map = GetInputMap();
	if (!map.Custom() || notches == 0) return;
	// (A combo's when its first input is held: Left Shift+Mouse:WheelUp.)
	const auto control = map.Find(Input {SDLK_UNKNOWN, notches > 0 ? MOUSE_WHEEL_UP : MOUSE_WHEEL_DOWN}, IsHeld);
	if (control == INVALID_CONTROL) return;
	if (g_wheel.control != control) {
		if (g_wheel.down) SetControl(g_wheel.control, false, FROM_MOUSE);
		g_wheel = {control, 0, false, 0};
	}
	g_wheel.pending = std::min(WHEEL_QUEUED, g_wheel.pending + std::abs(notches));
	(void)UpdateWheel(SDL_GetTicks64());
}

void HostInputReleaseHeld(bool keys) {
	std::vector<Press> kept;
	for (const auto& press: g_pressed) {
		if (keys || press.input.mouse_button != 0) {
			SetControl(press.control, false, Source(press.input));
		} else {
			kept.push_back(press);
		}
	}
	g_pressed = std::move(kept);
	// (The wheel's press in flight, and the notches queued after it, would reach the game behind the dialog.)
	if (g_wheel.down) SetControl(g_wheel.control, false, FROM_MOUSE);
	g_wheel = {};
}

static bool EnableMouseCamera(bool automatic) {
	if (!SetRelativeMouseMode(true)) {
		return false;
	}
	int ignored_x = 0;
	int ignored_y = 0;
	SDL_GetRelativeMouseState(&ignored_x, &ignored_y);
	g_mouse           = {};
	g_mouse.enabled   = true;
	g_mouse.automatic = automatic;
	g_mouse.next_poll = SDL_GetTicks64() + MOUSE_POLL_INTERVAL_MS;
	g_auto_motion     = 0;
	g_read_dx.store(0);
	g_read_dy.store(0);
	return true;
}

static void DisableMouseCamera() {
	g_read_active.store(false, std::memory_order_release);
	SetRelativeMouseMode(false);
	CenterMouseStick();
	g_mouse       = {};
	g_auto_motion = 0;
}

// KYTY_MOUSE_AUTO: 0 only F7 takes the mouse; 1 its use takes it too; unset: its use takes it when the keymap plays
// with the mouse (a mapping of a mouse button or the wheel), so a pad-only setup never loses its cursor to a bumped mouse.
static bool MouseAutoGrab() {
	static const bool automatic = [] {
		const char* value = std::getenv("KYTY_MOUSE_AUTO");
		if (value != nullptr && std::string_view(value) == "0") return false;
		if (value != nullptr && std::string_view(value) == "1") return true;
		return GetInputMap().UsesMouse();
	}();
	return automatic;
}

void HostInputToggleMouseToJoystick() {
	if (g_mouse.enabled) {
		DisableMouseCamera();
		g_mouse_user_off = true;
		LOGF("Mouse to right stick: disabled (F7 to take it again)\n");
		return;
	}

	g_mouse_user_off = false;
	if (EnableMouseCamera(false)) {
		LOGF("Mouse to right stick: enabled (F7 to release)\n");
	}
}

void HostInputMouseActivity(int delta_x, int delta_y, bool button) {
	if (g_mouse.enabled && !g_mouse.suspended && !button &&
	    Loader::DemonsSoulsMouseCamera::AddMotion(delta_x, delta_y, GetInputMap().MouseSensitivity())) {
		// The direct mouse camera took it; the stick stays centred.
	} else if (g_mouse.enabled && !g_mouse.suspended && !button && MouseReadSync()) {
		g_read_dx.fetch_add(delta_x, std::memory_order_acq_rel);
		g_read_dy.fetch_add(delta_y, std::memory_order_acq_rel);
	}
	if (g_mouse.enabled || g_mouse_user_off || !MouseAutoGrab() || SDL_GetKeyboardFocus() == nullptr) {
		return;
	}
	if (!button) {
		const uint64_t now = SDL_GetTicks64();
		if (g_auto_motion == 0 || now > g_auto_motion_start + MOUSE_AUTO_WINDOW_MS) {
			g_auto_motion       = 0;
			g_auto_motion_start = now;
		}
		g_auto_motion += std::abs(delta_x) + std::abs(delta_y);
		if (g_auto_motion < MOUSE_AUTO_MIN_MOVE) {
			return;
		}
	}
	if (EnableMouseCamera(true)) {
		g_swallow_next_down = button && MouseSwallowClick();
		LOGF("Mouse to right stick: enabled by the mouse's use (F7 to release; the pad's use releases it)\n");
	}
}

void HostInputPadActivity() {
	if (!g_mouse.enabled || !g_mouse.automatic) {
		return;
	}
	DisableMouseCamera();
	LOGF("Mouse to right stick: released for the pad (the mouse's use takes it again)\n");
}

void HostInputSuspendMouse(bool suspend) {
	if (!g_mouse.enabled || g_mouse.suspended == suspend) {
		return;
	}
	if (suspend) {
		g_read_active.store(false, std::memory_order_release);
		SetRelativeMouseMode(false);
		CenterMouseStick();
		g_mouse.suspended = true;
		return;
	}
	if (SetRelativeMouseMode(true)) {
		int ignored_x = 0;
		int ignored_y = 0;
		SDL_GetRelativeMouseState(&ignored_x, &ignored_y);
		g_mouse.suspended = false;
		g_mouse.next_poll = SDL_GetTicks64() + MOUSE_POLL_INTERVAL_MS;
	}
}

int PollMouse(uint64_t now_ms) {
	if (now_ms < g_mouse.next_poll) {
		return static_cast<int>(g_mouse.next_poll - now_ms);
	}
	g_mouse.next_poll = now_ms + MOUSE_POLL_INTERVAL_MS;

	int delta_x = 0;
	int delta_y = 0;
	SDL_GetRelativeMouseState(&delta_x, &delta_y);
	if ((delta_x == 0 && delta_y == 0) || Loader::DemonsSoulsMouseCamera::Live()) {
		CenterMouseStick();
		return MOUSE_POLL_INTERVAL_MS;
	}

	MouseToJoystick(delta_x, delta_y);
	g_mouse.output = true;
	return MOUSE_POLL_INTERVAL_MS;
}

// The cursor over the window hides 3 s after the mouse last moved and shows again when it moves (issue #129). (The mouse
// as a stick hides it anyway: relative mode.)
constexpr uint64_t CURSOR_HIDE_MS  = 3000;
constexpr int      CURSOR_MIN_MOVE = 4; // pixels
static uint64_t    g_cursor_moved  = 0;
static bool        g_cursor_hidden = false;
static bool        g_cursor_known  = false;
static int         g_cursor_x = 0, g_cursor_y = 0; // where the mouse last counted as moved

// KYTY_HIDE_CURSOR=1: the cursor never shows over the window; 0: as above. The Steam Deck build's default is 1: Steam
// Input's own mouse (the gyro, the trackpads) moved it into view while the right stick turned the camera.
static bool CursorAlwaysHidden() {
	static const bool hidden = [] {
		const char* value = std::getenv("KYTY_HIDE_CURSOR");
#if defined(KYTY_STEAM_DECK)
		return value == nullptr || std::string_view(value) != "0";
#else
		return value != nullptr && std::string_view(value) == "1";
#endif
	}();
	return hidden;
}

static void NoteCursorEvent(const SDL_Event& event) {
	if (event.type != SDL_MOUSEMOTION) return;
	// (Motion of a few pixels is not counted: a mouse resting on the desk, or its software, can report tiny moves on its
	// own, which kept the cursor shown for good, issue #188.)
	const int dx = event.motion.x - g_cursor_x, dy = event.motion.y - g_cursor_y;
	if (g_cursor_known && dx * dx + dy * dy < CURSOR_MIN_MOVE * CURSOR_MIN_MOVE) return;
	g_cursor_known = true;
	g_cursor_x     = event.motion.x;
	g_cursor_y     = event.motion.y;
	g_cursor_moved = SDL_GetTicks64();
	if (g_cursor_hidden && !CursorAlwaysHidden()) {
		SDL_ShowCursor(SDL_ENABLE);
		g_cursor_hidden = false;
	}
}

bool HostInputWaitEvent(SDL_Event* event) {
	// (A wheel notch's press or release due within the wait: the wait ends then.)
	const int  wheel_ms = UpdateWheel(SDL_GetTicks64());
	const auto capped   = [wheel_ms](int timeout_ms) {
		return wheel_ms >= 0 ? std::min(timeout_ms, wheel_ms) : timeout_ms;
	};
	if (!g_mouse.enabled || g_mouse.suspended || SDL_GetKeyboardFocus() == nullptr) {
		g_read_active.store(false, std::memory_order_release);
		CenterMouseStick();
		const uint64_t now = SDL_GetTicks64();
		if (g_cursor_moved == 0) g_cursor_moved = now;
		if (!g_cursor_hidden && (CursorAlwaysHidden() || now >= g_cursor_moved + CURSOR_HIDE_MS)) {
			SDL_ShowCursor(SDL_DISABLE);
			g_cursor_hidden = true;
		}
		if (g_cursor_hidden && wheel_ms < 0) {
			if (SDL_WaitEvent(event) == 0) {
				EXIT("%s\n", SDL_GetError());
			}
			NoteCursorEvent(*event);
			return true;
		}
		SDL_ClearError();
		const int cursor_ms = g_cursor_hidden ? wheel_ms : static_cast<int>(g_cursor_moved + CURSOR_HIDE_MS - now);
		if (SDL_WaitEventTimeout(event, capped(cursor_ms)) != 0) {
			NoteCursorEvent(*event);
			return true;
		}
		if (SDL_GetError()[0] != '\0') {
			EXIT("%s\n", SDL_GetError());
		}
		return false;
	}

	int timeout_ms = 0;
	if (MouseReadSync()) {
		// (The game's reads take the motion: MouseStickAtRead. SDL's own sum is only emptied here.)
		int ignored_x = 0;
		int ignored_y = 0;
		SDL_GetRelativeMouseState(&ignored_x, &ignored_y);
		if (!g_read_active.load(std::memory_order_acquire)) {
			g_read_dx.store(0);
			g_read_dy.store(0);
		}
		g_mouse.output = true; // (the game's reads set the stick: centred when the camera lets the mouse go)
		g_read_active.store(true, std::memory_order_release);
		timeout_ms = capped(100);
	} else {
		timeout_ms = capped(PollMouse(SDL_GetTicks64()));
	}
	SDL_ClearError();
	if (SDL_WaitEventTimeout(event, timeout_ms) != 0) {
		return true;
	}
	if (SDL_GetError()[0] != '\0') {
		EXIT("%s\n", SDL_GetError());
	}
	return false;
}

} // namespace Libs::Graphics
