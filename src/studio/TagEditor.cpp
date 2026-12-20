#include "TagEditor.h"

#include "MediaTags.h"
#include "StudioPages.h"
#include "TagForm.h"

#include <shobjidl.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <cstdio>
#include <future>
#include <system_error>
#include <thread>

namespace maximus_studio::pages {
namespace {

using Microsoft::WRL::ComPtr;

constexpr UINT WM_APP_TAGS_SAVED = WM_APP + 41;
constexpr wchar_t kImagePatterns[] = L"*.jpg;*.jpeg;*.png;*.gif;*.bmp;*.webp";

static_assert(IDC_TAG_LYRICS == IDC_TAG_TITLE + tagform::kLyrics, "one box per slot, in the order of tagform::Slot");
constexpr int BoxId(int slot) { return IDC_TAG_TITLE + slot; }

struct PictureType {
    const wchar_t* name; // as MediaTags.h names it
    const wchar_t* label;
};
constexpr PictureType kPictureTypes[] = {
    {L"Other", TrNoop(L"Other")},
    {L"File Icon", TrNoop(L"File icon")},
    {L"Other File Icon", TrNoop(L"Other file icon")},
    {L"Front Cover", TrNoop(L"Front cover")},
    {L"Back Cover", TrNoop(L"Back cover")},
    {L"Leaflet Page", TrNoop(L"Leaflet page")},
    {L"Media", TrNoop(L"Media")},
    {L"Lead Artist", TrNoop(L"Lead artist")},
    {L"Artist", TrNoop(L"Artist")},
    {L"Conductor", TrNoop(L"Conductor")},
    {L"Band", TrNoop(L"Band")},
    {L"Composer", TrNoop(L"Composer")},
    {L"Lyricist", TrNoop(L"Lyricist")},
    {L"Recording Location", TrNoop(L"Recording location")},
    {L"During Recording", TrNoop(L"During recording")},
    {L"During Performance", TrNoop(L"During performance")},
    {L"Movie Screen Capture", TrNoop(L"Screen capture")},
    {L"Coloured Fish", TrNoop(L"Coloured fish")},
    {L"Illustration", TrNoop(L"Illustration")},
    {L"Band Logo", TrNoop(L"Band logo")},
    {L"Publisher Logo", TrNoop(L"Publisher logo")}};

int TypeIndex(std::wstring_view type) {
    for (size_t i = 0; i < std::size(kPictureTypes); ++i)
        if (type == kPictureTypes[i].name) return static_cast<int>(i);
    return -1;
}

std::wstring TypeLabel(const std::wstring& type) {
    const int index = TypeIndex(type);
    return index >= 0 ? std::wstring(Tr(kPictureTypes[static_cast<size_t>(index)].label)) : type;
}

// Everything the controls that can change while the file is being written.
constexpr int kLocked[] = {BoxId(0), BoxId(1), BoxId(2), BoxId(3), BoxId(4), BoxId(5), BoxId(6), BoxId(7), BoxId(8), BoxId(9), BoxId(10),
                           IDC_TAG_PICTURES, IDC_TAG_PICTURE_TYPE, IDC_TAG_PICTURE_ADD, IDC_TAG_PICTURE_SAVE, IDC_TAG_PICTURE_REMOVE,
                           IDC_TAG_FIELDS, IDC_TAG_FIELD_ADD, IDC_TAG_FIELD_EDIT, IDC_TAG_FIELD_REMOVE, IDOK, IDCANCEL};

struct Editor {
    std::filesystem::path path;
    tagform::Form form;
    std::function<void()> release;
    std::future<tags::WriteResult> pending;
    HBITMAP preview = nullptr;
    bool saving = false;
    bool saved = false;
    DialogLook look;

    ~Editor() {
        if (preview) DeleteObject(preview);
    }
};

Editor* EditorOf(HWND dlg) { return reinterpret_cast<Editor*>(GetWindowLongPtrW(dlg, DWLP_USER)); }

std::wstring BoxText(HWND dlg, int id) {
    const HWND box = GetDlgItem(dlg, id);
    std::wstring text(static_cast<size_t>(GetWindowTextLengthW(box)) + 1, L'\0');
    text.resize(static_cast<size_t>(GetWindowTextW(box, text.data(), static_cast<int>(text.size()))));
    return text;
}

tagform::Texts ReadBoxes(HWND dlg) {
    tagform::Texts texts;
    for (int slot = 0; slot < tagform::kSlotCount; ++slot) texts[static_cast<size_t>(slot)] = BoxText(dlg, BoxId(slot));
    return texts;
}

void Warn(HWND dlg, const std::wstring& text) { ShowBox(dlg, text, MB_OK | MB_ICONWARNING); }

std::wstring Duration(int ms) {
    const int total = (ms + 500) / 1000;
    wchar_t text[32]{};
    if (total >= 3600) swprintf_s(text, L"%d:%02d:%02d", total / 3600, total / 60 % 60, total % 60);
    else swprintf_s(text, L"%d:%02d", total / 60, total % 60);
    return text;
}

// "FLAC · 44.1 kHz · 2 ch · 16 bit · 912 kbit/s · 3:45 · 28.3 MB": units everybody reads, so no translation.
std::wstring Describe(const tags::Info& info, const std::filesystem::path& path) {
    std::vector<std::wstring> parts;
    wchar_t text[48]{};
    if (!info.format.empty()) parts.push_back(info.format);
    if (info.audio.sampleRate > 0) {
        swprintf_s(text, L"%g kHz", info.audio.sampleRate / 1000.0);
        parts.emplace_back(text);
    }
    if (info.audio.channels > 0) {
        swprintf_s(text, L"%d ch", info.audio.channels);
        parts.emplace_back(text);
    }
    if (info.audio.bitsPerSample > 0) {
        swprintf_s(text, L"%d bit", info.audio.bitsPerSample);
        parts.emplace_back(text);
    }
    if (info.audio.bitrate > 0) {
        swprintf_s(text, L"%d kbit/s", info.audio.bitrate);
        parts.emplace_back(text);
    }
    if (info.audio.lengthMs > 0) parts.push_back(Duration(info.audio.lengthMs));
    std::error_code error;
    const auto size = std::filesystem::file_size(path, error);
    if (!error) parts.push_back(tagform::FormatSize(size));
    std::wstring line;
    for (const std::wstring& part : parts) {
        if (!line.empty()) line += L" \u00B7 ";
        line += part;
    }
    return line;
}

const wchar_t* ReadFailure(tags::Status status) {
    switch (status) {
    case tags::Status::NotFound: return Tr(L"The file no longer exists.");
    case tags::Status::Unsupported: return Tr(L"This format cannot store tags.");
    case tags::Status::Unreadable: return Tr(L"The file cannot be read: it may be damaged or in use.");
    default: return Tr(L"The tags of this file cannot be read.");
    }
}

const wchar_t* WriteFailure(tags::Status status) {
    switch (status) {
    case tags::Status::NotFound: return Tr(L"The file no longer exists.");
    case tags::Status::Unsupported: return Tr(L"This format cannot store tags.");
    case tags::Status::InUse: return Tr(L"Another program is using this file. Close it and try again.");
    case tags::Status::ReadOnly: return Tr(L"The file is read-only, or its location refuses changes.");
    case tags::Status::TooLarge: return Tr(L"These tags exceed the limits of the editor: too many fields, values or pictures, or too large.");
    default: return Tr(L"The file could not be saved. It was left unchanged.");
    }
}

// The picture scaled to fit `width` x `height` pixels (never enlarged), centered on the dialog color: null if Windows has no
// decoder for it (WebP needs an extension from the Microsoft Store). `size`: the picture's own size.
HBITMAP RenderPicture(const std::vector<std::uint8_t>& data, int width, int height, SIZE& size) {
    size = {};
    if (data.empty() || data.size() > MAXDWORD || width <= 0 || height <= 0) return nullptr;
    ComPtr<IWICImagingFactory> factory;
    ComPtr<IWICStream> stream;
    ComPtr<IWICBitmapDecoder> decoder;
    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory))) ||
        FAILED(factory->CreateStream(&stream)) ||
        FAILED(stream->InitializeFromMemory(const_cast<BYTE*>(data.data()), static_cast<DWORD>(data.size()))) ||
        FAILED(factory->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &decoder)) ||
        FAILED(decoder->GetFrame(0, &frame)))
        return nullptr;
    UINT w = 0, h = 0;
    if (FAILED(frame->GetSize(&w, &h)) || !w || !h || static_cast<unsigned long long>(w) * h > 200'000'000ull) return nullptr;
    size = {static_cast<LONG>(w), static_cast<LONG>(h)};
    const double scale = std::min({1.0, static_cast<double>(width) / w, static_cast<double>(height) / h});
    const UINT scaledW = std::max<UINT>(1, static_cast<UINT>(w * scale + 0.5));
    const UINT scaledH = std::max<UINT>(1, static_cast<UINT>(h * scale + 0.5));
    ComPtr<IWICBitmapScaler> scaler;
    ComPtr<IWICFormatConverter> converter;
    if (FAILED(factory->CreateBitmapScaler(&scaler)) ||
        FAILED(scaler->Initialize(frame.Get(), scaledW, scaledH, WICBitmapInterpolationModeFant)) ||
        FAILED(factory->CreateFormatConverter(&converter)) ||
        FAILED(converter->Initialize(scaler.Get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0.0,
                                     WICBitmapPaletteTypeCustom)))
        return nullptr;
    std::vector<BYTE> pixels(static_cast<size_t>(scaledW) * scaledH * 4);
    if (FAILED(converter->CopyPixels(nullptr, scaledW * 4, static_cast<UINT>(pixels.size()), pixels.data()))) return nullptr;
    BITMAPINFO info{};
    info.bmiHeader = {sizeof(BITMAPINFOHEADER), width, -height, 1, 32, BI_RGB};
    void* bits = nullptr;
    HBITMAP bitmap = CreateDIBSection(nullptr, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!bitmap || !bits) {
        if (bitmap) DeleteObject(bitmap);
        return nullptr;
    }
    const COLORREF face = GetSysColor(COLOR_BTNFACE);
    const BYTE red = GetRValue(face), green = GetGValue(face), blue = GetBValue(face);
    auto* out = static_cast<BYTE*>(bits);
    for (size_t i = 0; i < static_cast<size_t>(width) * height; ++i) {
        out[i * 4] = blue;
        out[i * 4 + 1] = green;
        out[i * 4 + 2] = red;
        out[i * 4 + 3] = 255;
    }
    const int left = (width - static_cast<int>(scaledW)) / 2, top = (height - static_cast<int>(scaledH)) / 2;
    for (UINT y = 0; y < scaledH; ++y)
        for (UINT x = 0; x < scaledW; ++x) {
            const BYTE* from = &pixels[(static_cast<size_t>(y) * scaledW + x) * 4];
            BYTE* to = out + (static_cast<size_t>(top + static_cast<int>(y)) * static_cast<size_t>(width) + static_cast<size_t>(left + static_cast<int>(x))) * 4;
            const unsigned behind = 255 - from[3]; // the picture is premultiplied
            to[0] = static_cast<BYTE>(from[0] + (blue * behind + 127) / 255);
            to[1] = static_cast<BYTE>(from[1] + (green * behind + 127) / 255);
            to[2] = static_cast<BYTE>(from[2] + (red * behind + 127) / 255);
        }
    return bitmap;
}

// Win32 error: ERROR_FILE_TOO_LARGE above `limit` bytes.
DWORD ReadFileBytes(const std::wstring& path, size_t limit, std::vector<std::uint8_t>& bytes) {
    const HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (file == INVALID_HANDLE_VALUE) return GetLastError();
    DWORD error = ERROR_SUCCESS;
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(file, &size)) error = GetLastError();
    else if (size.QuadPart > static_cast<LONGLONG>(limit)) error = ERROR_FILE_TOO_LARGE;
    else {
        bytes.resize(static_cast<size_t>(size.QuadPart));
        size_t done = 0;
        while (done < bytes.size() && error == ERROR_SUCCESS) {
            DWORD read = 0;
            if (!ReadFile(file, bytes.data() + done, static_cast<DWORD>(std::min<size_t>(bytes.size() - done, 1u << 20)), &read, nullptr))
                error = GetLastError();
            else if (!read) error = ERROR_HANDLE_EOF;
            else done += read;
        }
    }
    CloseHandle(file);
    if (error) bytes.clear();
    return error;
}

DWORD WriteFileBytes(const std::wstring& path, const std::vector<std::uint8_t>& bytes) {
    const HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return GetLastError();
    DWORD error = ERROR_SUCCESS;
    size_t done = 0;
    while (done < bytes.size() && error == ERROR_SUCCESS) {
        DWORD written = 0;
        if (!WriteFile(file, bytes.data() + done, static_cast<DWORD>(std::min<size_t>(bytes.size() - done, 1u << 20)), &written, nullptr))
            error = GetLastError();
        else if (!written) error = ERROR_WRITE_FAULT;
        else done += written;
    }
    if (!CloseHandle(file) && error == ERROR_SUCCESS) error = GetLastError();
    return error;
}

std::wstring PickImage(HWND dlg) {
    ComPtr<IFileOpenDialog> picker;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&picker)))) return {};
    const COMDLG_FILTERSPEC types[] = {{Tr(L"Images"), kImagePatterns}, {Tr(L"All files"), L"*.*"}};
    picker->SetFileTypes(static_cast<UINT>(std::size(types)), types);
    DWORD options = 0;
    if (SUCCEEDED(picker->GetOptions(&options))) picker->SetOptions(options | FOS_FORCEFILESYSTEM | FOS_FILEMUSTEXIST);
    ComPtr<IShellItem> item;
    PWSTR chosen = nullptr;
    if (FAILED(picker->Show(dlg)) || FAILED(picker->GetResult(&item)) || FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &chosen)) || !chosen)
        return {};
    std::wstring path = chosen;
    CoTaskMemFree(chosen);
    return path;
}

std::wstring PickImageDestination(HWND dlg, const std::wstring& name) {
    ComPtr<IFileSaveDialog> picker;
    if (FAILED(CoCreateInstance(CLSID_FileSaveDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&picker)))) return {};
    const size_t dot = name.rfind(L'.');
    const std::wstring extension = dot == std::wstring::npos ? std::wstring() : name.substr(dot + 1);
    const std::wstring pattern = L"*." + (extension.empty() ? std::wstring(L"*") : extension);
    const COMDLG_FILTERSPEC types[] = {{Tr(L"Images"), pattern.c_str()}};
    picker->SetFileTypes(static_cast<UINT>(std::size(types)), types);
    if (!extension.empty()) picker->SetDefaultExtension(extension.c_str());
    picker->SetFileName(name.c_str());
    DWORD options = 0;
    if (SUCCEEDED(picker->GetOptions(&options))) picker->SetOptions(options | FOS_FORCEFILESYSTEM | FOS_OVERWRITEPROMPT);
    ComPtr<IShellItem> item;
    PWSTR chosen = nullptr;
    if (FAILED(picker->Show(dlg)) || FAILED(picker->GetResult(&item)) || FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &chosen)) || !chosen)
        return {};
    std::wstring path = chosen;
    CoTaskMemFree(chosen);
    return path;
}

void UpdateButtons(HWND dlg, const Editor& ed) {
    if (ed.saving) return;
    const HWND list = GetDlgItem(dlg, IDC_TAG_FIELDS);
    const bool picture = Selected(dlg, IDC_TAG_PICTURES) >= 0;
    const bool row = ListView_GetNextItem(list, -1, LVNI_SELECTED) >= 0;
    EnableWindow(GetDlgItem(dlg, IDC_TAG_PICTURES), !ed.form.pictures.empty());
    EnableWindow(GetDlgItem(dlg, IDC_TAG_PICTURE_TYPE), picture);
    EnableWindow(GetDlgItem(dlg, IDC_TAG_PICTURE_SAVE), picture);
    EnableWindow(GetDlgItem(dlg, IDC_TAG_PICTURE_REMOVE), picture);
    EnableWindow(GetDlgItem(dlg, IDC_TAG_PICTURE_ADD), ed.form.pictures.size() < tags::kMaxPictures);
    EnableWindow(GetDlgItem(dlg, IDC_TAG_FIELD_ADD), ed.form.other.size() + tagform::kSlotCount < tags::kMaxFields);
    EnableWindow(GetDlgItem(dlg, IDC_TAG_FIELD_EDIT), row);
    EnableWindow(GetDlgItem(dlg, IDC_TAG_FIELD_REMOVE), row);
}

void SetBusy(HWND dlg, Editor& ed, bool busy) {
    ed.saving = busy;
    for (const int id : kLocked) EnableWindow(GetDlgItem(dlg, id), !busy);
    if (busy) SetDlgItemTextW(dlg, IDC_TAG_STATUS, Tr(L"Saving…"));
    else {
        SetDlgItemTextW(dlg, IDC_TAG_STATUS, Tr(L"Separate several artists or genres with ;."));
        UpdateButtons(dlg, ed);
    }
}

// The picture selected in the list: preview, description and type.
void ShowPicture(HWND dlg, Editor& ed) {
    const int index = Selected(dlg, IDC_TAG_PICTURES);
    const bool have = index >= 0 && static_cast<size_t>(index) < ed.form.pictures.size();
    HBITMAP bitmap = nullptr;
    std::wstring text;
    int type = -1;
    if (have) {
        const tags::Picture& picture = ed.form.pictures[static_cast<size_t>(index)];
        RECT box{};
        GetClientRect(GetDlgItem(dlg, IDC_TAG_PICTURE), &box);
        SIZE size{};
        bitmap = RenderPicture(picture.data, box.right, box.bottom, size);
        type = TypeIndex(picture.type);
        text = TypeLabel(picture.type) + L"\r\n" + tagform::ImageKind(picture.mime);
        if (size.cx > 0) text += L"\r\n" + TrFormat(L"%ld × %ld pixels", size.cx, size.cy);
        text += L"\r\n" + tagform::FormatSize(picture.data.size());
        if (!bitmap) text += L"\r\n\r\n" + std::wstring(Tr(L"No preview: Windows cannot decode this picture."));
    } else {
        text = Tr(L"This file has no picture.");
    }
    SendDlgItemMessageW(dlg, IDC_TAG_PICTURE, STM_SETIMAGE, IMAGE_BITMAP, reinterpret_cast<LPARAM>(bitmap));
    if (ed.preview) DeleteObject(ed.preview);
    ed.preview = bitmap;
    InvalidateRect(GetDlgItem(dlg, IDC_TAG_PICTURE), nullptr, TRUE);
    SetDlgItemTextW(dlg, IDC_TAG_PICTURE_INFO, text.c_str());
    SendDlgItemMessageW(dlg, IDC_TAG_PICTURE_TYPE, CB_SETCURSEL, type, 0);
    UpdateButtons(dlg, ed);
}

void FillPictures(HWND dlg, Editor& ed, size_t select) {
    SendDlgItemMessageW(dlg, IDC_TAG_PICTURES, CB_RESETCONTENT, 0, 0);
    for (const tags::Picture& picture : ed.form.pictures) {
        const std::wstring label = TypeLabel(picture.type) + L": " + tagform::ImageKind(picture.mime) + L", " + tagform::FormatSize(picture.data.size());
        AddItem(dlg, IDC_TAG_PICTURES, label.c_str());
    }
    if (!ed.form.pictures.empty())
        SendDlgItemMessageW(dlg, IDC_TAG_PICTURES, CB_SETCURSEL, std::min(select, ed.form.pictures.size() - 1), 0);
    ShowPicture(dlg, ed);
}

void FillFields(HWND dlg, Editor& ed, int select) {
    const HWND list = GetDlgItem(dlg, IDC_TAG_FIELDS);
    SendMessageW(list, WM_SETREDRAW, FALSE, 0);
    ListView_DeleteAllItems(list);
    for (size_t i = 0; i < ed.form.other.size(); ++i) {
        const tags::Field& field = ed.form.other[i];
        LVITEMW item{};
        item.mask = LVIF_TEXT;
        item.iItem = static_cast<int>(i);
        item.pszText = const_cast<wchar_t*>(field.name.c_str());
        ListView_InsertItem(list, &item);
        const std::wstring summary = tagform::Summary(field);
        ListView_SetItemText(list, static_cast<int>(i), 1, const_cast<wchar_t*>(summary.c_str()));
    }
    const int count = static_cast<int>(ed.form.other.size());
    if (count > 0) {
        select = std::clamp(select, 0, count - 1);
        ListView_SetItemState(list, select, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
        ListView_EnsureVisible(list, select, FALSE);
    }
    SendMessageW(list, WM_SETREDRAW, TRUE, 0);
    InvalidateRect(list, nullptr, TRUE);
    UpdateButtons(dlg, ed);
}

void SetUpList(HWND dlg) {
    const HWND list = GetDlgItem(dlg, IDC_TAG_FIELDS);
    ListView_SetExtendedListViewStyle(list, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER | LVS_EX_LABELTIP);
    RECT client{};
    GetClientRect(list, &client);
    const int nameWidth = client.right * 2 / 5;
    LVCOLUMNW column{};
    column.mask = LVCF_TEXT | LVCF_WIDTH;
    column.pszText = const_cast<wchar_t*>(Tr(L"Field"));
    column.cx = nameWidth;
    ListView_InsertColumn(list, 0, &column);
    column.pszText = const_cast<wchar_t*>(Tr(L"Value"));
    column.cx = std::max<int>(1, client.right - nameWidth - GetSystemMetricsForDpi(SM_CXVSCROLL, GetDpiForWindow(dlg)));
    ListView_InsertColumn(list, 1, &column);
}

struct FieldDialog {
    tagform::Form* form = nullptr;
    std::wstring name, values; // as the dialog opens
    bool existing = false;     // the name is fixed: only the values change
    size_t index = 0;          // row of the field, once saved
    DialogLook look;
};

INT_PTR CALLBACK FieldProc(HWND dlg, UINT message, WPARAM wParam, LPARAM lParam) {
    if (message == WM_INITDIALOG) {
        auto* field = reinterpret_cast<FieldDialog*>(lParam);
        SetWindowLongPtrW(dlg, DWLP_USER, lParam);
        TranslateDialog(dlg);
        field->look.Attach(dlg);
        for (const std::wstring& name : tags::StandardFields())
            if (!tagform::Reserved(name)) AddItem(dlg, IDC_TAGF_NAME, name.c_str());
        SendDlgItemMessageW(dlg, IDC_TAGF_NAME, CB_LIMITTEXT, 64, 0);
        SendDlgItemMessageW(dlg, IDC_TAGF_VALUES, EM_SETLIMITTEXT, tags::kMaxValueChars, 0);
        SetDlgItemTextW(dlg, IDC_TAGF_NAME, field->name.c_str());
        SetDlgItemTextW(dlg, IDC_TAGF_VALUES, field->values.c_str());
        EnableWindow(GetDlgItem(dlg, IDC_TAGF_NAME), !field->existing);
        SetFocus(GetDlgItem(dlg, field->existing ? IDC_TAGF_VALUES : IDC_TAGF_NAME));
        return FALSE;
    }
    auto* field = reinterpret_cast<FieldDialog*>(GetWindowLongPtrW(dlg, DWLP_USER));
    if (field && field->look.Handle(dlg, message, wParam, lParam)) return TRUE;
    if (message != WM_COMMAND || !field || HIWORD(wParam) != BN_CLICKED) return FALSE;
    if (LOWORD(wParam) == IDCANCEL) {
        EndDialog(dlg, IDCANCEL);
        return TRUE;
    }
    if (LOWORD(wParam) != IDOK) return FALSE;
    const std::wstring name = BoxText(dlg, IDC_TAGF_NAME), values = BoxText(dlg, IDC_TAGF_VALUES);
    if (field->existing && values == field->values) { // untouched: the field stays as it was read
        EndDialog(dlg, IDCANCEL);
        return TRUE;
    }
    switch (tagform::SetOther(*field->form, name, values, field->index)) {
    case tagform::SetResult::Added:
    case tagform::SetResult::Replaced: EndDialog(dlg, IDOK); break;
    case tagform::SetResult::InvalidName:
        Warn(dlg, Tr(L"A field name has 1 to 64 printable ASCII characters, without = or ~."));
        SetFocus(GetDlgItem(dlg, IDC_TAGF_NAME));
        break;
    case tagform::SetResult::Reserved:
        Warn(dlg, TrFormat(L"%ls has its own box in the editor.", tags::NormalizeFieldName(name).c_str()));
        SetFocus(GetDlgItem(dlg, IDC_TAGF_NAME));
        break;
    case tagform::SetResult::NoValue:
        Warn(dlg, Tr(L"Enter at least one value."));
        SetFocus(GetDlgItem(dlg, IDC_TAGF_VALUES));
        break;
    case tagform::SetResult::Full:
        Warn(dlg, Tr(L"The file cannot hold more fields."));
        break;
    }
    return TRUE;
}

// A field of the list, new (row < 0) or the one at `row`.
void EditField(HWND dlg, Editor& ed, int row) {
    FieldDialog field;
    field.form = &ed.form;
    if (row >= 0) {
        if (static_cast<size_t>(row) >= ed.form.other.size()) return;
        field.name = ed.form.other[static_cast<size_t>(row)].name;
        field.values = tagform::ValuesText(ed.form.other[static_cast<size_t>(row)]);
        field.existing = true;
    }
    if (DialogBoxParamW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDD_TAG_FIELD), dlg, FieldProc, reinterpret_cast<LPARAM>(&field)) == IDOK)
        FillFields(dlg, ed, static_cast<int>(field.index));
}

void RemoveField(HWND dlg, Editor& ed) {
    const HWND list = GetDlgItem(dlg, IDC_TAG_FIELDS);
    const int row = ListView_GetNextItem(list, -1, LVNI_SELECTED);
    if (row < 0 || static_cast<size_t>(row) >= ed.form.other.size()) return;
    ed.form.other.erase(ed.form.other.begin() + row);
    FillFields(dlg, ed, row);
    SetFocus(GetDlgItem(dlg, ed.form.other.empty() ? IDC_TAG_FIELD_ADD : IDC_TAG_FIELDS));
}

void AddPicture(HWND dlg, Editor& ed) {
    const std::wstring file = PickImage(dlg);
    if (file.empty()) return;
    std::vector<std::uint8_t> bytes;
    if (const DWORD error = ReadFileBytes(file, tags::kMaxPictureBytes, bytes)) {
        if (error == ERROR_FILE_TOO_LARGE) Warn(dlg, Tr(L"The picture is larger than 16 MB."));
        else Report(dlg, Tr(L"Opening the picture"), static_cast<LSTATUS>(error));
        return;
    }
    const bool hasFront = std::any_of(ed.form.pictures.begin(), ed.form.pictures.end(),
                                      [](const tags::Picture& picture) { return picture.type == L"Front Cover"; });
    size_t index = 0;
    switch (tagform::AddPicture(ed.form, std::move(bytes), hasFront ? L"Other" : L"Front Cover", index)) {
    case tagform::PictureResult::Added: FillPictures(dlg, ed, index); break;
    case tagform::PictureResult::NotAnImage: Warn(dlg, Tr(L"This file is not a JPEG, PNG, GIF, BMP or WebP picture.")); break;
    case tagform::PictureResult::TooLarge: Warn(dlg, Tr(L"The picture is larger than 16 MB.")); break;
    case tagform::PictureResult::Full: Warn(dlg, Tr(L"A file cannot hold more than 16 pictures.")); break;
    }
}

void ExportPicture(HWND dlg, Editor& ed) {
    const int index = Selected(dlg, IDC_TAG_PICTURES);
    if (index < 0 || static_cast<size_t>(index) >= ed.form.pictures.size()) return;
    const tags::Picture& picture = ed.form.pictures[static_cast<size_t>(index)];
    const std::wstring path = PickImageDestination(dlg, tagform::PictureFileName(picture));
    if (path.empty()) return;
    if (const DWORD error = WriteFileBytes(path, picture.data)) Report(dlg, Tr(L"Saving the picture"), static_cast<LSTATUS>(error));
}

void RemovePicture(HWND dlg, Editor& ed) {
    const int index = Selected(dlg, IDC_TAG_PICTURES);
    if (index < 0 || static_cast<size_t>(index) >= ed.form.pictures.size()) return;
    ed.form.pictures.erase(ed.form.pictures.begin() + index);
    FillPictures(dlg, ed, static_cast<size_t>(index));
    SetFocus(GetDlgItem(dlg, ed.form.pictures.empty() ? IDC_TAG_PICTURE_ADD : IDC_TAG_PICTURES));
}

void ChangePictureType(HWND dlg, Editor& ed) {
    const int index = Selected(dlg, IDC_TAG_PICTURES), type = Selected(dlg, IDC_TAG_PICTURE_TYPE);
    if (index < 0 || static_cast<size_t>(index) >= ed.form.pictures.size() || type < 0 || static_cast<size_t>(type) >= std::size(kPictureTypes))
        return;
    ed.form.pictures[static_cast<size_t>(index)].type = kPictureTypes[static_cast<size_t>(type)].name;
    FillPictures(dlg, ed, static_cast<size_t>(index));
}

bool HasChanges(HWND dlg, const Editor& ed) {
    return !tagform::SameTags(tagform::Collect(ed.form, ReadBoxes(dlg)), ed.form.info);
}

void Save(HWND dlg, Editor& ed) {
    const tags::Info out = tagform::Collect(ed.form, ReadBoxes(dlg));
    if (tagform::SameTags(out, ed.form.info)) { // nothing to write: the file is not touched
        EndDialog(dlg, IDCANCEL);
        return;
    }
    if (ed.form.info.readOnly) {
        if (ShowBox(dlg, Tr(L"This file is read-only. Remove the read-only attribute and save?"), MB_YESNO | MB_ICONQUESTION) != IDYES)
            return;
        const DWORD attributes = GetFileAttributesW(ed.path.c_str());
        if (attributes == INVALID_FILE_ATTRIBUTES || !SetFileAttributesW(ed.path.c_str(), attributes & ~static_cast<DWORD>(FILE_ATTRIBUTE_READONLY))) {
            Report(dlg, Tr(L"Saving the tags"), static_cast<LSTATUS>(GetLastError()));
            return;
        }
        ed.form.info.readOnly = false;
    }
    if (ed.release) ed.release();
    SetBusy(dlg, ed, true);
    try {
        std::packaged_task<tags::WriteResult()> task([path = ed.path, out] { return tags::Write(path, out); });
        ed.pending = task.get_future();
        std::thread([dlg, task = std::move(task)]() mutable {
            task();
            PostMessageW(dlg, WM_APP_TAGS_SAVED, 0, 0);
        }).detach();
    } catch (const std::system_error&) {
        SetBusy(dlg, ed, false);
        Warn(dlg, WriteFailure(tags::Status::Failed));
    }
}

void Saved(HWND dlg, Editor& ed) {
    if (!ed.pending.valid()) return;
    tags::WriteResult result;
    try {
        result = ed.pending.get();
    } catch (const std::exception&) {
        result.status = tags::Status::Failed;
    }
    SetBusy(dlg, ed, false);
    if (result.status != tags::Status::Ok) {
        Warn(dlg, WriteFailure(result.status));
        return;
    }
    ed.saved = true;
    if (!result.rejected.empty()) {
        std::wstring names;
        for (const std::wstring& name : result.rejected) names += (names.empty() ? L"" : L", ") + name;
        ShowBox(dlg, TrFormat(L"Saved. This format cannot store: %ls.", names.c_str()), MB_OK | MB_ICONINFORMATION);
    }
    EndDialog(dlg, IDOK);
}

void Initialize(HWND dlg, Editor& ed) {
    TranslateDialog(dlg);
    ed.look.Attach(dlg);
    SetDlgItemTextW(dlg, IDC_TAG_FILE, ed.path.c_str());
    SetDlgItemTextW(dlg, IDC_TAG_INFO, Describe(ed.form.info, ed.path).c_str());
    for (int slot = 0; slot < tagform::kSlotCount; ++slot) {
        SendDlgItemMessageW(dlg, BoxId(slot), EM_SETLIMITTEXT, tags::kMaxValueChars, 0);
        SetDlgItemTextW(dlg, BoxId(slot), ed.form.shown[static_cast<size_t>(slot)].c_str());
    }
    for (const PictureType& type : kPictureTypes) AddItem(dlg, IDC_TAG_PICTURE_TYPE, Tr(type.label));
    SetUpList(dlg);
    FillFields(dlg, ed, 0);
    FillPictures(dlg, ed, 0);
    SetDlgItemTextW(dlg, IDC_TAG_STATUS, Tr(L"Separate several artists or genres with ;."));
}

INT_PTR CALLBACK EditorProc(HWND dlg, UINT message, WPARAM wParam, LPARAM lParam) {
    if (message == WM_INITDIALOG) {
        auto* ed = reinterpret_cast<Editor*>(lParam);
        SetWindowLongPtrW(dlg, DWLP_USER, lParam);
        Initialize(dlg, *ed);
        return TRUE;
    }
    Editor* ed = EditorOf(dlg);
    if (!ed) return FALSE;
    if (ed->look.Handle(dlg, message, wParam, lParam)) return TRUE;
    switch (message) {
    case WM_APP_TAGS_SAVED:
        Saved(dlg, *ed);
        return TRUE;
    case WM_NOTIFY: {
        const auto* header = reinterpret_cast<const NMHDR*>(lParam);
        if (header->idFrom != IDC_TAG_FIELDS || ed->saving) return FALSE;
        if (header->code == LVN_ITEMCHANGED) UpdateButtons(dlg, *ed);
        else if (header->code == NM_DBLCLK) EditField(dlg, *ed, ListView_GetNextItem(header->hwndFrom, -1, LVNI_SELECTED));
        else if (header->code == LVN_KEYDOWN) {
            const WORD key = reinterpret_cast<const NMLVKEYDOWN*>(lParam)->wVKey;
            if (key == VK_DELETE) RemoveField(dlg, *ed);
            else if (key == VK_F2) EditField(dlg, *ed, ListView_GetNextItem(header->hwndFrom, -1, LVNI_SELECTED));
        }
        return TRUE;
    }
    case WM_COMMAND: {
        const int id = LOWORD(wParam), code = HIWORD(wParam);
        if (ed->saving) return id == IDCANCEL; // closing is refused until the file is written
        if (id == IDC_TAG_PICTURES && code == CBN_SELCHANGE) ShowPicture(dlg, *ed);
        else if (id == IDC_TAG_PICTURE_TYPE && code == CBN_SELCHANGE) ChangePictureType(dlg, *ed);
        else if (code != BN_CLICKED) return FALSE;
        else switch (id) {
        case IDOK: Save(dlg, *ed); break;
        case IDCANCEL:
            if (!HasChanges(dlg, *ed) ||
                ShowBox(dlg, Tr(L"Discard your changes?"), MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) == IDYES)
                EndDialog(dlg, IDCANCEL);
            break;
        case IDC_TAG_PICTURE_ADD: AddPicture(dlg, *ed); break;
        case IDC_TAG_PICTURE_SAVE: ExportPicture(dlg, *ed); break;
        case IDC_TAG_PICTURE_REMOVE: RemovePicture(dlg, *ed); break;
        case IDC_TAG_FIELD_ADD: EditField(dlg, *ed, -1); break;
        case IDC_TAG_FIELD_EDIT: EditField(dlg, *ed, ListView_GetNextItem(GetDlgItem(dlg, IDC_TAG_FIELDS), -1, LVNI_SELECTED)); break;
        case IDC_TAG_FIELD_REMOVE: RemoveField(dlg, *ed); break;
        default: return FALSE;
        }
        return TRUE;
    }
    default:
        return FALSE;
    }
}

} // namespace

bool EditTags(HWND owner, const std::filesystem::path& path, const std::function<void()>& release) {
    Editor editor;
    editor.path = path;
    editor.release = release;
    tags::Info info;
    const HWND root = owner ? GetAncestor(owner, GA_ROOT) : nullptr;
    const HCURSOR previous = SetCursor(LoadCursorW(nullptr, IDC_WAIT));
    const tags::Status status = tags::Read(path, info);
    SetCursor(previous);
    if (status != tags::Status::Ok) {
        ShowBox(root, ReadFailure(status), MB_OK | MB_ICONWARNING);
        return false;
    }
    editor.form = tagform::Load(std::move(info));
    if (DialogBoxParamW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDD_TAGS), root, EditorProc, reinterpret_cast<LPARAM>(&editor)) == -1)
        Report(root, Tr(L"Opening the tag editor"), static_cast<LSTATUS>(GetLastError()));
    return editor.saved;
}

} // namespace maximus_studio::pages
