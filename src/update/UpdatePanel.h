#pragma once
// R9.0 Settings -> "Atualizações", the same in the Host and the Client.
#include <string>

#include "ui/Ui.h"
#include "update/AutoUpdater.h"

namespace orbit::update {

struct UpdatePanelActions {
    bool check = false, install = false, cancel = false, settingsChanged = false;
};
inline constexpr float kUpdatePanelHeight = 262;
// `feed` and `checkOnStart` are the application's settings; `busy`: a session is active, so restarting is not offered.
void DrawUpdatePanel(ui::Ui& ui, const ui::Rect& box, float labelW, const UpdateView& v, std::string& feed, bool& checkOnStart, bool busy, UpdatePanelActions& out);
[[nodiscard]] std::wstring StatusText(const UpdateView& v);

}  // namespace orbit::update
