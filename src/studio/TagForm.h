#pragma once
// What the tag editor shows of a file (MediaTags.h) and how it turns what the user typed back into tags. No window here:
// the editor's rules are tested without one. A box that was not changed leaves its field exactly as it was read, so
// that opening a file and saving it never rewrites what the user did not touch (several values, line breaks, case).
#include "MediaTags.h"

#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace maximus_studio::tagform {

// The boxes of the editor, in the order of its window.
enum Slot { kTitle, kArtist, kAlbum, kAlbumArtist, kTrack, kDisc, kDate, kGenre, kComposer, kComment, kLyrics, kSlotCount };

struct SlotSpec {
    const wchar_t* field; // the standard field the box holds
    bool multi;           // several values: written "A; B"
    bool block;           // several lines (comment, lyrics): line breaks belong to the value
};
const SlotSpec& SpecOf(Slot slot);

using Texts = std::array<std::wstring, kSlotCount>;

struct Form {
    tags::Info info;               // as read
    Texts shown;                   // text of each box when the form was loaded
    std::vector<tags::Field> other; // the fields no box holds (the rest of the standard ones, the custom ones), in list order
    std::vector<tags::Picture> pictures;
};

Form Load(tags::Info info);
// The tags to write: the boxes (`texts`) over the form; a box equal to what was shown keeps its field as read, an empty box
// removes it.
tags::Info Collect(const Form& form, const Texts& texts);
// Same fields (names, values in order) and same pictures (type, description, bytes), whatever their order.
bool SameTags(const tags::Info& a, const tags::Info& b);

// "A; B" for a box of several values, one text otherwise; a block uses CR LF, as an edit control does.
std::wstring Display(const tags::Field* field, const SlotSpec& spec);
// The values a box holds: separated by ';' for a `multi` box, else one (a block keeps its line breaks, as LF).
std::vector<std::wstring> Parse(std::wstring_view text, const SlotSpec& spec);

// One line for the list of other fields: the values joined by "; ", line breaks as spaces, shortened.
std::wstring Summary(const tags::Field& field);
// The values of a field, one per line (the field editor), and back (empty and repeated lines dropped).
std::wstring ValuesText(const tags::Field& field);
std::vector<std::wstring> ParseValues(std::wstring_view text);

enum class SetResult { Added, Replaced, InvalidName, Reserved, NoValue, Full };
// Adds or replaces a field of the list of other fields. `index` is the row it now has. A name that a box holds (TITLE...)
// is Reserved: the box is the place to edit it.
SetResult SetOther(Form& form, std::wstring_view name, std::wstring_view values, size_t& index);
bool Reserved(std::wstring_view name); // normalized name of a box

enum class PictureResult { Added, NotAnImage, TooLarge, Full };
// Adds a picture of `type` (a front cover goes first, as Read lists it); a file may hold several pictures of one type.
PictureResult AddPicture(Form& form, std::vector<std::uint8_t> bytes, std::wstring_view type, size_t& index);
// "JPEG", "PNG"... of an image mime type.
std::wstring ImageKind(std::wstring_view mime);
// File name for an exported picture: "Front Cover.jpg".
std::wstring PictureFileName(const tags::Picture& picture);
// "84 KB", "1.2 MB".
std::wstring FormatSize(std::uint64_t bytes);

} // namespace maximus_studio::tagform
