#pragma once

namespace trinity::gui
{
    // Active DLC frame only; cur is ui::CurrentMenu() (empty at tab root).
    void RenderDlc(const char* cur);
}
