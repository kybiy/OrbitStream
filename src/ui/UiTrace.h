#pragma once
// Opt-in interaction trace for real-mouse GUI tests. Active only when the environment variable
// ORBITSTREAM_UI_TRACE names a file path. Writes `<path>` (one line per click: "click\t<name>")
// and `<path>.elements` (the interactive elements of the last frame, client pixels).
// Element names are UI labels; text field contents are never written.
#include "ui/Ui.h"

namespace orbit::ui {
void TraceFrame(const Ui& ui, float scale);
}
