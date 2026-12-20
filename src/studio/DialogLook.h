#pragma once
// The look of the studio window for modal dialogs and message boxes: a band with the brand and the title over the gradient
// backdrop, the tinted caption, the glyphs of the buttons. One object per dialog, alive as long as the dialog.
#include <windows.h>

#include "StudioLook.h"

#include <functional>
#include <string_view>

namespace maximus_studio::net { struct TransferProgress; }

namespace maximus_studio::pages {

class DialogLook {
public:
    DialogLook() = default;
    DialogLook(const DialogLook&) = delete;
    DialogLook& operator=(const DialogLook&) = delete;
    ~DialogLook();

    // WM_INITDIALOG, once the texts are translated. A dialog that has no header of its own (no IDC_PAGE_TITLE control, as
    // Settings has) grows by the height of the band, its controls move down, it is centered again and its caption becomes
    // the title.
    void Attach(HWND dlg);
    // Call it first for every message of the dialog: a change of DPI, theme or contrast rebuilds the look. True when the
    // message is consumed (return TRUE from the dialog procedure).
    bool Handle(HWND dlg, UINT message, WPARAM wParam, LPARAM lParam);
    void SetTitle(HWND dlg, const wchar_t* title) const;
    StudioLook& Look() { return look_; }

private:
    void InjectHeader(HWND dlg);
    void SetHeadingFont(HWND dlg);

    StudioLook look_;
    HFONT heading_ = nullptr;
    LONG header_ = 0; // height of the band in pixels, 0 when the dialog draws its own
};

// Message box in the look of the studio. `type`: MB_OK, MB_OKCANCEL, MB_YESNO, MB_YESNOCANCEL or MB_RETRYCANCEL, with an
// MB_ICON* and MB_DEFBUTTON1..3 as for MessageBox. The result is the id of the button (IDOK, IDYES...). The buttons and the
// title are in the language of the studio, not the one of Windows. Nothing outside the dialog is touched: it is modal to
// the root of `owner` (or of the desktop when there is none).
int ShowBox(HWND owner, std::wstring_view text, UINT type = MB_OK);

HRESULT RunTransfer(HWND owner, const wchar_t* title, const std::function<HRESULT(net::TransferProgress&)>& work);

} // namespace maximus_studio::pages
