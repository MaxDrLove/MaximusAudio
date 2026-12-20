// TagForm.cpp - the window-free logic of the tag editor (declared in TagForm.h): turns the tags read from a media file
// into the text of the editor boxes, parses edited text back into tag values, and maintains the list of other
// fields and the embedded pictures. Plain functions on plain data (no UI, no file or registry access), so they are
// safe on any thread and are tested without a window. The guiding rule: a box the user did not edit leaves its
// field exactly as it was read, so opening and saving a file never rewrites what was not touched.
#include "TagForm.h"

#include <algorithm>
#include <cstdio>
#include <cwchar>

namespace maximus_studio::tagform {
namespace {

// One row per Slot, in the same order as the enum: the standard field name, then whether the box holds several values
// (separated by semicolons) and whether it is a multi-line block (comment, lyrics).
constexpr SlotSpec kSpecs[kSlotCount] = {
    {L"TITLE", false, false},       {L"ARTIST", true, false}, {L"ALBUM", false, false}, {L"ALBUMARTIST", true, false},
    {L"TRACKNUMBER", false, false}, {L"DISCNUMBER", false, false}, {L"DATE", false, false}, {L"GENRE", true, false},
    {L"COMPOSER", true, false},     {L"COMMENT", false, true}, {L"LYRICS", false, true}};

// Besides ASCII white space, the no-break space (U+00A0) and the ideographic space (U+3000) count as blanks: they come
// along with text pasted from web pages and CJK sources and would otherwise survive trimming.
bool IsSpace(wchar_t c) { return c == L' ' || c == L'\t' || c == L'\r' || c == L'\n' || c == 0xA0 || c == 0x3000; }

// Removes blanks (see IsSpace) at both ends; returns a view into the same text, nothing is copied.
std::wstring_view Trim(std::wstring_view text) {
    size_t begin = 0, end = text.size();
    while (begin < end && IsSpace(text[begin])) ++begin;
    while (end > begin && IsSpace(text[end - 1])) --end;
    return text.substr(begin, end - begin);
}

// CR LF, CR and LF all become `lineBreak`.
std::wstring Breaks(std::wstring_view text, std::wstring_view lineBreak) {
    std::wstring out;
    out.reserve(text.size());
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] == L'\r') {
            if (i + 1 < text.size() && text[i + 1] == L'\n') ++i;
            out += lineBreak;
        } else if (text[i] == L'\n') {
            out += lineBreak;
        } else {
            out += text[i];
        }
    }
    return out;
}

// Exact match on the normalized (upper case) field name; null when the file has no such field.
const tags::Field* Find(const std::vector<tags::Field>& fields, std::wstring_view name) {
    const auto found = std::find_if(fields.begin(), fields.end(), [&](const tags::Field& field) { return field.name == name; });
    return found == fields.end() ? nullptr : &*found;
}

// The mime type is not compared: it is derived from the bytes, which are.
bool SamePicture(const tags::Picture& a, const tags::Picture& b) {
    return a.type == b.type && a.description == b.description && a.data == b.data;
}

// At most `limit` characters, never ending in the middle of a surrogate pair.
std::wstring Clip(std::wstring_view text, size_t limit) {
    if (text.size() <= limit) return std::wstring(text);
    size_t end = limit;
    if (end > 0 && text[end - 1] >= 0xD800 && text[end - 1] <= 0xDBFF) --end;
    return std::wstring(text.substr(0, end));
}

} // namespace

const SlotSpec& SpecOf(Slot slot) { return kSpecs[slot]; }

// True when name (normalized first) is the field of one of the boxes. Those fields are edited in their box and are
// kept out of the list of other fields.
bool Reserved(std::wstring_view name) {
    const std::wstring key = tags::NormalizeFieldName(name);
    return std::any_of(std::begin(kSpecs), std::end(kSpecs), [&](const SlotSpec& spec) { return key == spec.field; });
}

// Text of a box for a field: several values are joined with a semicolon and a space, or with a blank line in a block
// box. Line breaks inside values are converted to what the box can display.
std::wstring Display(const tags::Field* field, const SlotSpec& spec) {
    if (!field) return {};
    std::wstring text;
    for (const std::wstring& value : field->values) {
        if (!text.empty()) text += spec.block ? L"\n\n" : L"; ";
        text += value;
    }
    // A box of one line cannot hold a line break: it shows a space, and keeps the field as read unless it is edited.
    return Breaks(text, spec.block ? L"\r\n" : L" ");
}

// The values typed in a box (inverse of Display). A multi box is split at each semicolon: pieces are trimmed, and
// empty pieces and values beyond kMaxValues are dropped. Any other box holds one value, trimmed and clipped to
// kMaxValueChars; a block keeps its line breaks (as LF) and a one-line box turns them into spaces.
std::vector<std::wstring> Parse(std::wstring_view text, const SlotSpec& spec) {
    std::vector<std::wstring> values;
    if (spec.multi) {
        for (size_t from = 0; from <= text.size();) {
            const size_t end = std::min(text.find(L';', from), text.size());
            const std::wstring_view piece = Trim(text.substr(from, end - from));
            if (!piece.empty() && values.size() < tags::kMaxValues) values.emplace_back(piece);
            from = end + 1;
        }
        return values;
    }
    std::wstring value(Trim(text));
    if (spec.block) value = Breaks(value, L"\n");
    else value = Breaks(value, L" ");
    value = Clip(value, tags::kMaxValueChars);
    if (!value.empty()) values.push_back(std::move(value));
    return values;
}

// Starts an edit: the boxes get the display text of their fields and everything else goes to the list of other fields.
// The tags as read are kept so that Collect can give back the fields of boxes that stay untouched.
Form Load(tags::Info info) {
    Form form;
    for (int slot = 0; slot < kSlotCount; ++slot)
        form.shown[slot] = Display(Find(info.fields, kSpecs[slot].field), kSpecs[slot]);
    for (const tags::Field& field : info.fields)
        if (!Reserved(field.name)) form.other.push_back(field);
    form.pictures = info.pictures;
    form.info = std::move(info);
    return form;
}

// The boxes come first, then the other fields. A box whose text equals what was shown at Load gives back its original
// field as read (several values, line breaks and case stay as they were); an edited box is parsed again, and an
// emptied one removes its field.
tags::Info Collect(const Form& form, const Texts& texts) {
    tags::Info out = form.info;
    out.fields.clear();
    for (int slot = 0; slot < kSlotCount; ++slot) {
        const tags::Field* original = Find(form.info.fields, kSpecs[slot].field);
        if (texts[slot] == form.shown[slot]) {
            if (original) out.fields.push_back(*original);
            continue;
        }
        std::vector<std::wstring> values = Parse(texts[slot], kSpecs[slot]);
        if (!values.empty()) out.fields.push_back({kSpecs[slot].field, std::move(values)});
    }
    out.fields.insert(out.fields.end(), form.other.begin(), form.other.end());
    out.pictures = form.pictures;
    return out;
}

// Used to decide whether there is anything to save. The order of fields does not matter, and pictures are paired one
// to one in any order (used marks the ones already matched, so a duplicate cannot match twice).
bool SameTags(const tags::Info& a, const tags::Info& b) {
    if (a.fields.size() != b.fields.size() || a.pictures.size() != b.pictures.size()) return false;
    for (const tags::Field& field : a.fields) {
        const tags::Field* other = Find(b.fields, field.name);
        if (!other || other->values != field.values) return false;
    }
    std::vector<bool> used(b.pictures.size(), false);
    for (const tags::Picture& picture : a.pictures) {
        bool found = false;
        for (size_t i = 0; i < b.pictures.size() && !found; ++i) {
            if (used[i] || !SamePicture(picture, b.pictures[i])) continue;
            used[i] = found = true;
        }
        if (!found) return false;
    }
    return true;
}

// One-line preview of a field for the list: values joined with a semicolon, breaks and tabs shown as spaces, cut to
// 200 characters in all (199 plus an ellipsis).
std::wstring Summary(const tags::Field& field) {
    std::wstring text;
    for (const std::wstring& value : field.values) {
        if (!text.empty()) text += L"; ";
        text += Breaks(value, L" ");
    }
    std::replace(text.begin(), text.end(), L'\t', L' ');
    constexpr size_t kLimit = 200;
    if (text.size() > kLimit) {
        text.resize(kLimit - 1);
        if (text.back() >= 0xD800 && text.back() <= 0xDBFF) text.pop_back(); // not in the middle of a surrogate pair
        text += L'\u2026';
    }
    return text;
}

// One value per line for the field editor. A line break inside a value would be read back as two values, so it is
// shown as a space.
std::wstring ValuesText(const tags::Field& field) {
    std::wstring text;
    for (const std::wstring& value : field.values) {
        if (!text.empty()) text += L"\r\n";
        text += Breaks(value, L" ");
    }
    return text;
}

// Inverse of ValuesText: each non-empty line is a value (trimmed, clipped). Repeated lines and values beyond kMaxValues
// are dropped.
std::vector<std::wstring> ParseValues(std::wstring_view text) {
    std::vector<std::wstring> values;
    const std::wstring lines = Breaks(text, L"\n");
    for (size_t from = 0; from <= lines.size();) {
        const size_t end = std::min(lines.find(L'\n', from), lines.size());
        const std::wstring_view line = Trim(std::wstring_view(lines).substr(from, end - from));
        if (!line.empty() && values.size() < tags::kMaxValues &&
            std::find(values.begin(), values.end(), line) == values.end())
            values.emplace_back(Clip(line, tags::kMaxValueChars));
        from = end + 1;
    }
    return values;
}

// Checks run in a fixed order: valid name, not a box field, at least one value, then replace an existing field of that
// name or add a new one. The capacity test counts the box slots as well, since every box may become a field when the
// file is saved.
SetResult SetOther(Form& form, std::wstring_view name, std::wstring_view values, size_t& index) {
    const std::wstring key = tags::NormalizeFieldName(name);
    if (key.empty()) return SetResult::InvalidName;
    if (Reserved(key)) return SetResult::Reserved;
    std::vector<std::wstring> parsed = ParseValues(values);
    if (parsed.empty()) return SetResult::NoValue;
    const auto found = std::find_if(form.other.begin(), form.other.end(), [&](const tags::Field& field) { return field.name == key; });
    if (found != form.other.end()) {
        found->values = std::move(parsed);
        index = static_cast<size_t>(found - form.other.begin());
        return SetResult::Replaced;
    }
    if (form.other.size() + kSlotCount >= tags::kMaxFields) return SetResult::Full;
    form.other.push_back({key, std::move(parsed)});
    index = form.other.size() - 1;
    return SetResult::Added;
}

// The mime type is detected from the bytes themselves, not from a file extension. Checks run in order: it must be a
// known image, within the size limit, and the picture count must not be exceeded. An empty type means a front cover.
PictureResult AddPicture(Form& form, std::vector<std::uint8_t> bytes, std::wstring_view type, size_t& index) {
    const std::wstring mime = tags::ImageMimeType(bytes);
    if (bytes.empty() || mime.empty()) return PictureResult::NotAnImage;
    if (bytes.size() > tags::kMaxPictureBytes) return PictureResult::TooLarge;
    tags::Picture picture;
    picture.type = type.empty() ? std::wstring(L"Front Cover") : std::wstring(type);
    picture.mime = mime;
    picture.data = std::move(bytes);
    if (form.pictures.size() >= tags::kMaxPictures) return PictureResult::Full;
    if (picture.type == L"Front Cover") { // the front cover comes first, as Read lists it
        form.pictures.insert(form.pictures.begin(), std::move(picture));
        index = 0;
    } else {
        form.pictures.push_back(std::move(picture));
        index = form.pictures.size() - 1;
    }
    return PictureResult::Added;
}

// Short name of an image type for the picture list; an unknown type shows the part after the slash in upper case.
std::wstring ImageKind(std::wstring_view mime) {
    if (mime == L"image/jpeg" || mime == L"image/jpg") return L"JPEG";
    if (mime == L"image/png") return L"PNG";
    if (mime == L"image/gif") return L"GIF";
    if (mime == L"image/bmp") return L"BMP";
    if (mime == L"image/webp") return L"WebP";
    const size_t slash = mime.find(L'/');
    std::wstring kind(slash == std::wstring_view::npos ? mime : mime.substr(slash + 1));
    for (wchar_t& c : kind)
        if (c >= L'a' && c <= L'z') c = static_cast<wchar_t>(c - L'a' + L'A');
    return kind;
}

// Bytes up to 1 KB, then whole kilobytes (rounded to nearest) up to 1 MB, then megabytes with one decimal.
std::wstring FormatSize(std::uint64_t bytes) {
    wchar_t text[48]{};
    const std::uint64_t kilobytes = (bytes + 512) / 1024;
    if (bytes < 1024) swprintf_s(text, L"%llu B", static_cast<unsigned long long>(bytes));
    else if (kilobytes < 1024) swprintf_s(text, L"%llu KB", static_cast<unsigned long long>(kilobytes));
    else swprintf_s(text, L"%.1f MB", static_cast<double>(bytes) / (1024.0 * 1024.0));
    return text;
}

// Suggested name for an exported picture: the picture type plus the extension of its image kind. Characters that are
// not allowed in Windows file names, and control characters, become underscores.
std::wstring PictureFileName(const tags::Picture& picture) {
    const std::wstring kind = ImageKind(picture.mime);
    const wchar_t* extension = kind == L"JPEG" ? L".jpg" : kind == L"PNG" ? L".png" : kind == L"GIF" ? L".gif" : kind == L"BMP" ? L".bmp"
                               : kind == L"WebP" ? L".webp" : L".img";
    std::wstring name = picture.type.empty() ? std::wstring(L"Cover") : picture.type;
    for (wchar_t& c : name)
        if (wcschr(L"\\/:*?\"<>|", c) || c < 0x20) c = L'_';
    return name + extension;
}

} // namespace maximus_studio::tagform
