//
//  JoystickModule.cpp
//  raylib-miniscript
//
//  The `joystick` module: raw joystick and gamepad input, with no mapping.
//
//  raylib's gamepad API presents every device as an Xbox-style pad.  On
//  desktop it reads them only through glfwGetGamepadState, which reports
//  nothing at all for a device GLFW has no SDL-style mapping for -- as is
//  common with off-brand pads (issue #17).  On web it assumes every pad uses
//  the browser's "standard" layout, so an unrecognized pad's buttons get the
//  wrong names.  The raylib functions are left doing exactly that; this
//  module is the alternative: axes and buttons by index, as the device
//  reports them, like Unity's (and so Mini Micro's) joystick input.
//
//  Desktop: GLFW's raw joystick API (glfwGetJoystickAxes/Buttons/Hats),
//  which needs no mapping.  Each hat (D-pad) is appended to the axes as two
//  more axes, x then y, each -1, 0 or 1 (up is -1, as on the sticks), as
//  Unity does.  GLFW also reports each hat as four extra buttons at the end
//  of the button list (its GLFW_JOYSTICK_HAT_BUTTONS default, which raylib
//  leaves on); those are dropped, so a D-pad does not appear twice.
//
//  Web: the browser Gamepad API, via emscripten.  For a pad the browser
//  recognizes (mapping "standard"), it has already moved the analog triggers
//  out of the axes into buttons 6 and 7, and reports the D-pad as buttons
//  12-15.  Those stay buttons, but are also appended as axes: the triggers
//  scaled to -1 (released) .. 1, then the D-pad as an x, y pair like a hat
//  on desktop.  So triggers and D-pads are axes on every platform, as they
//  are in raw HID.
//
//  Axis and button order is whatever the platform's HID layer gives, and
//  that differs: GLFW sorts axes by HID usage (X, Y, Z, ...), while browsers
//  each have their own rules (Firefox keeps the device's own order, for
//  example), and the Gamepad API does not expose the usages that would let
//  us reconcile them.  So the same unrecognized device can number its axes
//  differently on desktop and in each browser, just as in Unity.
//
//  Each frame's state is a snapshot, taken where raylib polls its own input
//  (after EndDrawing), so every read within a frame agrees, and presses and
//  releases are found by comparing with the previous snapshot.  Nothing is
//  polled until a script first uses the module.
//

#include "JoystickModule.h"
#include "HostMap.h"
#include "Sandbox.h"
#include "miniscript.h"
#include "macros.h"
#include "raylib.h"
#include <cstring>
#include <string>

#ifdef PLATFORM_WEB
  #include <emscripten/html5.h>
#else
  #define GLFW_INCLUDE_NONE
  #include "GLFW/glfw3.h"
#endif

using namespace MiniScript;

//----------------------------------------------------------------------
// State
//----------------------------------------------------------------------

static const int kMaxJoysticks = 8;
static const int kMaxAxes = 16;
static const int kMaxButtons = 32;

struct JoystickState {
	bool present = false;
	std::string name;
	int axisCount = 0;
	int buttonCount = 0;
	float axes[kMaxAxes] = {};
	bool buttons[kMaxButtons] = {};
	bool prevButtons[kMaxButtons] = {};
};

static JoystickState joysticks[kMaxJoysticks];
static bool polling = false;   // set by the first use of the module

// Read the current state of every joystick into `joysticks` (leaving
// prevButtons alone).
static void ReadJoysticks() {
#ifdef PLATFORM_WEB
	int count = 0;
	if (emscripten_sample_gamepad_data() == EMSCRIPTEN_RESULT_SUCCESS) {
		count = emscripten_get_num_gamepads();
	}
	for (int j = 0; j < kMaxJoysticks; j++) {
		JoystickState& js = joysticks[j];
		EmscriptenGamepadEvent pad;
		if (j >= count || emscripten_get_gamepad_status(j, &pad) != EMSCRIPTEN_RESULT_SUCCESS
				|| !pad.connected) {
			js.present = false;
			js.name.clear();
			js.axisCount = js.buttonCount = 0;
			memset(js.axes, 0, sizeof(js.axes));
			memset(js.buttons, 0, sizeof(js.buttons));
			continue;
		}
		js.present = true;
		js.name = pad.id;
		int axisCount = pad.numAxes < kMaxAxes ? pad.numAxes : kMaxAxes;
		for (int a = 0; a < axisCount; a++) js.axes[a] = (float)pad.axis[a];
		// A standard-mapped pad has its analog triggers in buttons 6 and 7;
		// make them axes too (see the header comment).
		if (strcmp(pad.mapping, "standard") == 0 && pad.numButtons > 7) {
			for (int t = 6; t <= 7 && axisCount < kMaxAxes; t++) {
				js.axes[axisCount++] = (float)(pad.analogButton[t] * 2.0 - 1.0);
			}
		}
		// Its D-pad is buttons 12-15 (up, down, left, right); make it an
		// axis pair too, like a hat on desktop.
		if (strcmp(pad.mapping, "standard") == 0 && pad.numButtons > 15) {
			if (axisCount < kMaxAxes) {
				js.axes[axisCount++] = (float)(pad.digitalButton[15] - pad.digitalButton[14]);
			}
			if (axisCount < kMaxAxes) {
				js.axes[axisCount++] = (float)(pad.digitalButton[13] - pad.digitalButton[12]);
			}
		}
		js.axisCount = axisCount;
		for (int a = axisCount; a < kMaxAxes; a++) js.axes[a] = 0;
		int buttonCount = pad.numButtons < kMaxButtons ? pad.numButtons : kMaxButtons;
		for (int b = 0; b < buttonCount; b++) js.buttons[b] = pad.digitalButton[b];
		for (int b = buttonCount; b < kMaxButtons; b++) js.buttons[b] = false;
		js.buttonCount = buttonCount;
	}
#else
	// GLFW is initialized by InitWindow; before that (or after CloseWindow)
	// there are no joysticks to ask about.
	bool ready = IsWindowReady();
	for (int j = 0; j < kMaxJoysticks; j++) {
		JoystickState& js = joysticks[j];
		int axisCount = 0, buttonCount = 0, hatCount = 0;
		const float* axes = nullptr;
		const unsigned char* buttons = nullptr;
		const unsigned char* hats = nullptr;
		js.present = ready && glfwJoystickPresent(GLFW_JOYSTICK_1 + j);
		if (js.present) {
			const char* name = glfwGetJoystickName(GLFW_JOYSTICK_1 + j);
			js.name = name ? name : "";
			axes = glfwGetJoystickAxes(GLFW_JOYSTICK_1 + j, &axisCount);
			buttons = glfwGetJoystickButtons(GLFW_JOYSTICK_1 + j, &buttonCount);
			hats = glfwGetJoystickHats(GLFW_JOYSTICK_1 + j, &hatCount);
			if (axes == nullptr) axisCount = 0;
			if (buttons == nullptr) buttonCount = 0;
			if (hats == nullptr) hatCount = 0;
			// Drop the four buttons GLFW appends for each hat (see the
			// header comment); the hats become axes below instead.
			if (buttonCount >= hatCount * 4) buttonCount -= hatCount * 4;
		} else {
			js.name.clear();
		}
		if (axisCount > kMaxAxes) axisCount = kMaxAxes;
		if (buttonCount > kMaxButtons) buttonCount = kMaxButtons;
		for (int a = 0; a < kMaxAxes; a++) js.axes[a] = a < axisCount ? axes[a] : 0;
		for (int h = 0; h < hatCount && axisCount < kMaxAxes; h++) {
			int hat = hats[h];
			js.axes[axisCount++] = (float)(((hat & GLFW_HAT_RIGHT) ? 1 : 0) - ((hat & GLFW_HAT_LEFT) ? 1 : 0));
			if (axisCount < kMaxAxes) {
				js.axes[axisCount++] = (float)(((hat & GLFW_HAT_DOWN) ? 1 : 0) - ((hat & GLFW_HAT_UP) ? 1 : 0));
			}
		}
		for (int b = 0; b < kMaxButtons; b++) {
			js.buttons[b] = b < buttonCount && buttons[b] == GLFW_PRESS;
		}
		js.axisCount = axisCount;
		js.buttonCount = buttonCount;
	}
#endif
}

void UpdateJoysticks() {
	if (!polling) return;
	for (auto& js : joysticks) memcpy(js.prevButtons, js.buttons, sizeof(js.buttons));
	ReadJoysticks();
}

// Called by every function of the module: start polling, if this is the
// first use.  A button already held at that moment is not a press.
static void StartPolling() {
	if (polling) return;
	polling = true;
	ReadJoysticks();
	for (auto& js : joysticks) memcpy(js.prevButtons, js.buttons, sizeof(js.buttons));
}

void ResetJoystickState() {
	polling = false;
	for (auto& js : joysticks) js = JoystickState();
}

// The given joystick, or null if the index is out of range.
static JoystickState* Joystick(Context& context) {
	StartPolling();
	int j = context.GetArg(0).IntValue();
	if (j < 0 || j >= kMaxJoysticks) return nullptr;
	return &joysticks[j];
}

// The button index argument, or -1 if it (or the joystick) is out of range.
static int ButtonIndex(Context& context, JoystickState* js) {
	int b = context.GetArg(1).IntValue();
	if (js == nullptr || b < 0 || b >= kMaxButtons) return -1;
	return b;
}

//----------------------------------------------------------------------
// Module registration
//----------------------------------------------------------------------

// The template of each program's own `joystick` (see HostMap.h), filled once
// by AddJoystickIntrinsics.
static ValueDict joystickMap;

static Value BuildJoystickModule() { return GCManager::NewMapFromDict(joystickMap); }

static HostMap& JoystickHostMap() {
	static HostMap hostMap("joystick", BuildJoystickModule);
	return hostMap;
}

static IntrinsicResult intrinsic_joystick(Context context, IntrinsicResult partialResult) {
	return IntrinsicResult(JoystickHostMap().Get());
}

void AddJoystickIntrinsics() {
	Intrinsic i;

	i = Intrinsic::Create("");
	i.AddParam("joystick", 0);
	i.set_Code(INTRINSIC_LAMBDA {
		JoystickState* js = Joystick(context);
		return IntrinsicResult(js != nullptr && js->present);
	});
	joystickMap.SetValue("isPresent", WithNote(i,
		"Check if a joystick or gamepad is connected at the given index (0-7)"));

	i = Intrinsic::Create("");
	i.AddParam("joystick", 0);
	i.set_Code(INTRINSIC_LAMBDA {
		JoystickState* js = Joystick(context);
		if (js == nullptr || !js->present) return IntrinsicResult(Value::emptyString);
		return IntrinsicResult(js->name.c_str());
	});
	joystickMap.SetValue("name", WithNote(i,
		"Get the name of the given joystick, as the system (or browser) reports it; "
		"empty if none is connected"));

	i = Intrinsic::Create("");
	i.AddParam("joystick", 0);
	i.set_Code(INTRINSIC_LAMBDA {
		JoystickState* js = Joystick(context);
		return IntrinsicResult(js != nullptr ? js->axisCount : 0);
	});
	joystickMap.SetValue("axisCount", WithNote(i,
		"Get the number of axes the given joystick reports (0 if none is connected)"));

	i = Intrinsic::Create("");
	i.AddParam("joystick", 0);
	i.set_Code(INTRINSIC_LAMBDA {
		JoystickState* js = Joystick(context);
		return IntrinsicResult(js != nullptr ? js->buttonCount : 0);
	});
	joystickMap.SetValue("buttonCount", WithNote(i,
		"Get the number of buttons the given joystick reports (0 if none is connected)"));

	i = Intrinsic::Create("");
	i.AddParam("joystick", 0);
	i.AddParam("axis", 0);
	i.set_Code(INTRINSIC_LAMBDA {
		JoystickState* js = Joystick(context);
		if (sandbox::InputBlocked()) return IntrinsicResult(Value::zero);
		int a = context.GetArg(1).IntValue();
		if (js == nullptr || a < 0 || a >= js->axisCount) return IntrinsicResult(Value::zero);
		return IntrinsicResult((double)js->axes[a]);
	});
	joystickMap.SetValue("axis", WithNote(i,
		"Get the value of one axis of the given joystick, -1 to 1, by its raw index (0 if "
		"there is no such axis).  Analog triggers are axes too, usually resting at -1, "
		"and so is each D-pad (hat), as an x, y pair of -1, 0 or 1 (up is -1).  Axis order "
		"is the platform's, and can differ between desktop and each browser for the same device."));

	i = Intrinsic::Create("");
	i.AddParam("joystick", 0);
	i.AddParam("button", 0);
	i.set_Code(INTRINSIC_LAMBDA {
		JoystickState* js = Joystick(context);
		if (sandbox::InputBlocked()) return IntrinsicResult(false);
		int b = ButtonIndex(context, js);
		return IntrinsicResult(b >= 0 && js->buttons[b]);
	});
	joystickMap.SetValue("buttonDown", WithNote(i,
		"Check if a button of the given joystick is being held down, by its raw index"));

	i = Intrinsic::Create("");
	i.AddParam("joystick", 0);
	i.AddParam("button", 0);
	i.set_Code(INTRINSIC_LAMBDA {
		JoystickState* js = Joystick(context);
		if (sandbox::InputBlocked()) return IntrinsicResult(false);
		int b = ButtonIndex(context, js);
		return IntrinsicResult(b >= 0 && js->buttons[b] && !js->prevButtons[b]);
	});
	joystickMap.SetValue("buttonPressed", WithNote(i,
		"Check if a button of the given joystick was pressed since the previous frame"));

	i = Intrinsic::Create("");
	i.AddParam("joystick", 0);
	i.AddParam("button", 0);
	i.set_Code(INTRINSIC_LAMBDA {
		JoystickState* js = Joystick(context);
		if (sandbox::InputBlocked()) return IntrinsicResult(false);
		int b = ButtonIndex(context, js);
		return IntrinsicResult(b >= 0 && !js->buttons[b] && js->prevButtons[b]);
	});
	joystickMap.SetValue("buttonReleased", WithNote(i,
		"Check if a button of the given joystick was released since the previous frame"));

	JoystickHostMap().Prepare();

	Intrinsic f = Intrinsic::Create("joystick");
	f.set_Code(intrinsic_joystick);
}
