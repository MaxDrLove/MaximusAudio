// Offline test of the rules of the tag editor (TagForm.h), without any window: what each box shows, what is written back
// (a box that was not touched leaves its field exactly as it was read), the list of other fields, the pictures, and the
// whole chain with the real tag engine on a generated WAV file: reading a file and saving it unchanged never rewrites it.
#include <windows.h>

#include "MediaTags.h"
#include "Network.h"
#include "TagForm.h"

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

namespace fs = std::filesystem;
namespace tags = maximus_studio::tags;
namespace tagform = maximus_studio::tagform;
namespace net = maximus_studio::net;

namespace {

int g_failures = 0;

void Check(bool ok, const char* what) {
    if (ok) return;
    std::fprintf(stderr, "FAIL: %s\n", what);
    ++g_failures;
}

void Expect(bool ok, const char* what, const std::wstring& got) {
    if (ok) return;
    std::fprintf(stderr, "FAIL: %s (got: %s)\n", what, net::WideToUtf8(got).c_str());
    ++g_failures;
}

using Bytes = std::vector<std::uint8_t>;

void Put(Bytes& out, std::string_view text) { out.insert(out.end(), text.begin(), text.end()); }
void Le16(Bytes& out, unsigned value) { out.push_back(static_cast<std::uint8_t>(value)); out.push_back(static_cast<std::uint8_t>(value >> 8)); }
void Le32(Bytes& out, std::uint32_t value) { Le16(out, value & 0xFFFF); Le16(out, value >> 16); }
void Be32(Bytes& out, std::uint32_t value) {
    for (int shift = 24; shift >= 0; shift -= 8) out.push_back(static_cast<std::uint8_t>(value >> shift));
}

// The first bytes of each kind of picture: enough for the tag engine to recognize the format.
Bytes Jpeg() { return {0xFF, 0xD8, 0xFF, 0xE0, 0x00, 0x10, 'J', 'F', 'I', 'F', 0x00, 0x01, 0x01, 0x00, 0x00, 0x01, 0x00, 0x01, 0x00, 0x00}; }
Bytes Png() {
    Bytes out{0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
    Be32(out, 13);
    Put(out, "IHDR");
    Be32(out, 2);
    Be32(out, 2);
    out.insert(out.end(), {8, 2, 0, 0, 0});
    Be32(out, 0);
    return out;
}
Bytes Gif() {
    Bytes out;
    Put(out, "GIF89a");
    Le16(out, 1);
    Le16(out, 1);
    out.insert(out.end(), {0x00, 0x00, 0x00});
    return out;
}
Bytes Bmp() {
    Bytes out;
    Put(out, "BM");
    Le32(out, 70);
    Le32(out, 0);
    Le32(out, 54);
    Le32(out, 40);
    Le32(out, 2);
    Le32(out, 2);
    Le16(out, 1);
    Le16(out, 24);
    out.resize(54, 0);
    return out;
}
Bytes Webp() {
    Bytes out;
    Put(out, "RIFF");
    Le32(out, 22);
    Put(out, "WEBPVP8 ");
    Le32(out, 10);
    out.insert(out.end(), {0x00, 0x00, 0x00, 0x9D, 0x01, 0x2A});
    Le16(out, 2);
    Le16(out, 2);
    return out;
}

tags::Field Field(const wchar_t* name, std::vector<std::wstring> values) { return {name, std::move(values)}; }

tags::Picture Picture(const wchar_t* type, Bytes data, const wchar_t* description = L"") {
    tags::Picture picture;
    picture.type = type;
    picture.description = description;
    picture.data = std::move(data);
    return picture;
}

const tags::Field* Find(const tags::Info& info, const wchar_t* name) {
    for (const tags::Field& field : info.fields)
        if (field.name == name) return &field;
    return nullptr;
}

std::wstring Joined(const tags::Field* field) {
    std::wstring text;
    if (!field) return L"<none>";
    for (const std::wstring& value : field->values) text += (text.empty() ? L"" : L"|") + value;
    return text;
}

bool IsLoneSurrogate(const std::wstring& text) {
    for (size_t i = 0; i < text.size(); ++i) {
        const wchar_t c = text[i];
        if (c >= 0xD800 && c <= 0xDBFF) {
            if (i + 1 >= text.size() || text[i + 1] < 0xDC00 || text[i + 1] > 0xDFFF) return true;
            ++i;
        } else if (c >= 0xDC00 && c <= 0xDFFF) {
            return true;
        }
    }
    return false;
}

tags::Info SampleInfo() {
    tags::Info info;
    info.format = L"MP3";
    info.fields = {Field(L"TITLE", {L"Song"}),
                   Field(L"ARTIST", {L"Dua Lipa", L"Elton John"}),
                   Field(L"ALBUM", {L"Album"}),
                   Field(L"TRACKNUMBER", {L"3"}),
                   Field(L"GENRE", {L"Pop", L"Dance"}),
                   Field(L"COMMENT", {L"first\nsecond", L"another"}),
                   Field(L"LYRICIST", {L"Writer"}),
                   Field(L"LYRICS", {L"one\ntwo\nthree"}),
                   Field(L"MOOD", {L"Happy"}),
                   Field(L"MY CUSTOM", {L"a", L"b", L"c"})};
    info.pictures = {Picture(L"Front Cover", Jpeg(), L"front"), Picture(L"Back Cover", Png())};
    return info;
}

void Slots() {
    using tagform::Slot;
    struct Row {
        Slot slot;
        const wchar_t* field;
        bool multi, block;
    };
    const Row rows[] = {{tagform::kTitle, L"TITLE", false, false},       {tagform::kArtist, L"ARTIST", true, false},
                        {tagform::kAlbum, L"ALBUM", false, false},       {tagform::kAlbumArtist, L"ALBUMARTIST", true, false},
                        {tagform::kTrack, L"TRACKNUMBER", false, false}, {tagform::kDisc, L"DISCNUMBER", false, false},
                        {tagform::kDate, L"DATE", false, false},         {tagform::kGenre, L"GENRE", true, false},
                        {tagform::kComposer, L"COMPOSER", true, false},  {tagform::kComment, L"COMMENT", false, true},
                        {tagform::kLyrics, L"LYRICS", false, true}};
    Check(std::size(rows) == tagform::kSlotCount, "slots: every box of the editor has a row in the test");
    for (const Row& row : rows) {
        const tagform::SlotSpec& spec = tagform::SpecOf(row.slot);
        Expect(std::wstring(spec.field) == row.field && spec.multi == row.multi && spec.block == row.block, "slots: field and kind of a box", row.field);
        Expect(tags::IsStandardField(spec.field), "slots: every box holds a standard field of the engine", row.field);
        Expect(tagform::Reserved(spec.field), "slots: a box name is reserved", row.field);
    }
    Check(tagform::Reserved(L"title") && tagform::Reserved(L"  Artist ") && tagform::Reserved(L"albumartist"), "reserved: case and spaces do not matter");
    Check(!tagform::Reserved(L"BPM") && !tagform::Reserved(L"MY CUSTOM") && !tagform::Reserved(L"") && !tagform::Reserved(L"a=b"), "reserved: the other fields stay free");
}

void DisplayAndParse() {
    const tagform::SlotSpec& title = tagform::SpecOf(tagform::kTitle);
    const tagform::SlotSpec& artist = tagform::SpecOf(tagform::kArtist);
    const tagform::SlotSpec& comment = tagform::SpecOf(tagform::kComment);

    Check(tagform::Display(nullptr, title).empty(), "display: no field, no text");
    const tags::Field artists = Field(L"ARTIST", {L"A", L"B"});
    Expect(tagform::Display(&artists, artist) == L"A; B", "display: several values of a box of several values", tagform::Display(&artists, artist));
    const tags::Field twoLines = Field(L"TITLE", {L"x\r\ny\nz\rw"});
    Expect(tagform::Display(&twoLines, title) == L"x y z w", "display: a box of one line shows a space for every kind of line break", tagform::Display(&twoLines, title));
    const tags::Field comments = Field(L"COMMENT", {L"a\nb", L"c"});
    Expect(tagform::Display(&comments, comment) == L"a\r\nb\r\n\r\nc", "display: a block uses CR LF and a blank line between values", tagform::Display(&comments, comment));

    const auto parsed = [](const wchar_t* text, tagform::Slot slot) {
        std::wstring joined;
        for (const std::wstring& value : tagform::Parse(text, tagform::SpecOf(slot))) joined += (joined.empty() ? L"" : L"|") + value;
        return joined;
    };
    Expect(parsed(L"A; B;;  ;C", tagform::kArtist) == L"A|B|C", "parse: values separated by semicolons, empty ones dropped", parsed(L"A; B;;  ;C", tagform::kArtist));
    Expect(parsed(L"A;B", tagform::kGenre) == L"A|B", "parse: no space needed after the semicolon", parsed(L"A;B", tagform::kGenre));
    Expect(parsed(L"  \t ", tagform::kArtist).empty() && parsed(L";;;", tagform::kArtist).empty(), "parse: blanks hold no value", parsed(L";;;", tagform::kArtist));
    Expect(parsed(L"\u00A0A\u3000; \u00A0B", tagform::kArtist) == L"A|B", "parse: no-break and ideographic spaces are trimmed", parsed(L"\u00A0A\u3000; \u00A0B", tagform::kArtist));
    Expect(parsed(L"\u30C7\u30E5\u30A2\u30FB\u30EA\u30D1; \u062F\u0648\u0627; \U0001F3B5", tagform::kArtist) == L"\u30C7\u30E5\u30A2\u30FB\u30EA\u30D1|\u062F\u0648\u0627|\U0001F3B5",
           "parse: every script and emoji", parsed(L"\u30C7\u30E5\u30A2\u30FB\u30EA\u30D1; \u062F\u0648\u0627; \U0001F3B5", tagform::kArtist));
    std::wstring many;
    for (int i = 0; i < 100; ++i) many += L"v" + std::to_wstring(i) + L";";
    Check(tagform::Parse(many, artist).size() == tags::kMaxValues, "parse: no more values than a field holds");
    Expect(parsed(L"  Hello  ", tagform::kTitle) == L"Hello", "parse: a single value is trimmed", parsed(L"  Hello  ", tagform::kTitle));
    Expect(parsed(L"a;b", tagform::kTitle) == L"a;b", "parse: a box of one value keeps its semicolons", parsed(L"a;b", tagform::kTitle));
    Expect(parsed(L"a\r\nb", tagform::kTitle) == L"a b", "parse: a line break in a box of one line becomes a space", parsed(L"a\r\nb", tagform::kTitle));
    Expect(parsed(L"line1\r\nline2\r\n\r\n", tagform::kComment) == L"line1\nline2", "parse: a block keeps its lines as LF, the end is trimmed", parsed(L"line1\r\nline2\r\n\r\n", tagform::kComment));
    Expect(parsed(L"a\rb\nc\r\nd", tagform::kLyrics) == L"a\nb\nc\nd", "parse: every kind of line break of a block", parsed(L"a\rb\nc\r\nd", tagform::kLyrics));
    Check(parsed(L"", tagform::kComment).empty(), "parse: an empty block holds nothing");

    // The limit never cuts a surrogate pair in two (an emoji at the boundary).
    std::wstring long_text(tags::kMaxValueChars - 1, L'a');
    long_text += L"\U0001F3B5";
    long_text += L"zzz";
    const std::vector<std::wstring> clipped = tagform::Parse(long_text, title);
    Check(clipped.size() == 1 && clipped[0].size() <= tags::kMaxValueChars && !IsLoneSurrogate(clipped[0]), "parse: a long value is cut before a surrogate pair, not inside it");
    std::wstring exact(tags::kMaxValueChars, L'b');
    Check(tagform::Parse(exact, title)[0].size() == tags::kMaxValueChars, "parse: a value of exactly the limit is kept whole");
}

void LoadAndCollect() {
    const tags::Info info = SampleInfo();
    const tagform::Form form = tagform::Load(info);
    Expect(form.shown[tagform::kTitle] == L"Song" && form.shown[tagform::kArtist] == L"Dua Lipa; Elton John" &&
               form.shown[tagform::kGenre] == L"Pop; Dance" && form.shown[tagform::kTrack] == L"3",
           "load: the boxes show the fields", form.shown[tagform::kArtist]);
    Expect(form.shown[tagform::kComment] == L"first\r\nsecond\r\n\r\nanother" && form.shown[tagform::kLyrics] == L"one\r\ntwo\r\nthree",
           "load: the blocks show their lines", form.shown[tagform::kComment]);
    Check(form.shown[tagform::kAlbumArtist].empty() && form.shown[tagform::kDate].empty() && form.shown[tagform::kComposer].empty(), "load: a missing field is an empty box");
    std::wstring others;
    for (const tags::Field& field : form.other) others += field.name + L",";
    Expect(others == L"LYRICIST,MOOD,MY CUSTOM,", "load: the other fields are the ones no box holds, in order", others);
    Check(form.pictures.size() == 2 && form.pictures[0].type == L"Front Cover", "load: the pictures");

    // Untouched boxes: nothing changes, not even what a box cannot show.
    tags::Info same = tagform::Collect(form, form.shown);
    Check(tagform::SameTags(same, info), "collect: opening and saving changes nothing");
    Check(Find(same, L"COMMENT") && Find(same, L"COMMENT")->values.size() == 2 && Find(same, L"COMMENT")->values[0] == L"first\nsecond", "collect: a block read with a line break keeps it");
    Check(same.format == L"MP3", "collect: what is not a tag (the format) is carried along");

    tags::Info withBreak = info;
    withBreak.fields[0].values = {L"Two\nLines"};
    const tagform::Form breakForm = tagform::Load(withBreak);
    Check(breakForm.shown[tagform::kTitle] == L"Two Lines", "load: the box of one line shows a space for a line break");
    Check(Find(tagform::Collect(breakForm, breakForm.shown), L"TITLE")->values[0] == L"Two\nLines", "collect: that line break is kept while the box is not touched");
    tagform::Texts retyped = breakForm.shown;
    retyped[tagform::kTitle] = L"Two Lines ";
    Check(Find(tagform::Collect(breakForm, retyped), L"TITLE")->values[0] == L"Two Lines", "collect: the box edited replaces it, trimmed");

    // Edits.
    tagform::Texts texts = form.shown;
    texts[tagform::kTitle] = L"New title";
    texts[tagform::kArtist] = L"Dua Lipa; Someone Else; ";
    texts[tagform::kAlbum].clear();
    texts[tagform::kDate] = L"2024-05-17";
    texts[tagform::kComment] = L"just one\r\nline";
    const tags::Info edited = tagform::Collect(form, texts);
    Expect(Joined(Find(edited, L"TITLE")) == L"New title", "collect: a box edited replaces its field", Joined(Find(edited, L"TITLE")));
    Expect(Joined(Find(edited, L"ARTIST")) == L"Dua Lipa|Someone Else", "collect: a box of several values is split again", Joined(Find(edited, L"ARTIST")));
    Check(!Find(edited, L"ALBUM"), "collect: an emptied box removes its field");
    Check(Find(edited, L"DATE") && Find(edited, L"DATE")->values[0] == L"2024-05-17", "collect: a box filled adds its field");
    Expect(Joined(Find(edited, L"COMMENT")) == L"just one\nline", "collect: a block edited is one value with LF", Joined(Find(edited, L"COMMENT")));
    Expect(Joined(Find(edited, L"GENRE")) == L"Pop|Dance" && Joined(Find(edited, L"LYRICIST")) == L"Writer" && Joined(Find(edited, L"MY CUSTOM")) == L"a|b|c",
           "collect: the fields that were not touched stay", Joined(Find(edited, L"GENRE")));
    Check(Find(edited, L"TITLE") == &edited.fields.front(), "collect: the boxes come first, in the order of the window");
    Check(edited.fields.back().name == L"MY CUSTOM", "collect: the other fields follow, in their order");

    // Typing the same text again (even after changing it) is no change.
    tagform::Texts again = form.shown;
    again[tagform::kTitle] = L"Something";
    again[tagform::kTitle] = form.shown[tagform::kTitle];
    Check(tagform::SameTags(tagform::Collect(form, again), info), "collect: a box brought back to its text is untouched");

    // A form without anything.
    const tagform::Form empty = tagform::Load(tags::Info{});
    Check(tagform::Collect(empty, empty.shown).fields.empty() && empty.other.empty() && empty.pictures.empty(), "collect: a file without tags stays without tags");
    tagform::Texts filled{};
    filled[tagform::kTitle] = L"First tag";
    Check(Joined(Find(tagform::Collect(empty, filled), L"TITLE")) == L"First tag", "collect: the first tags of a file");

    // The form is not modified by Collect.
    const tagform::Form copy = tagform::Load(info);
    tagform::Collect(copy, texts);
    Check(tagform::SameTags(copy.info, info) && copy.shown == tagform::Load(info).shown, "collect: the form is left as it was");
}

void Comparison() {
    const tags::Info a = SampleInfo();
    tags::Info b = a;
    Check(tagform::SameTags(a, b), "same: identical tags");
    std::swap(b.fields.front(), b.fields.back());
    Check(tagform::SameTags(a, b), "same: the order of the fields does not matter");
    std::swap(b.pictures[0], b.pictures[1]);
    Check(tagform::SameTags(a, b), "same: the order of the pictures does not matter");
    b = a;
    b.fields[1].values = {L"Elton John", L"Dua Lipa"};
    Check(!tagform::SameTags(a, b), "same: the order of the values does matter");
    b = a;
    b.fields.pop_back();
    Check(!tagform::SameTags(a, b), "same: a field less");
    b = a;
    b.fields.push_back(Field(L"EXTRA", {L"x"}));
    Check(!tagform::SameTags(a, b), "same: a field more");
    b = a;
    b.fields[0].name = L"TITLE2";
    Check(!tagform::SameTags(a, b), "same: another name");
    b = a;
    b.pictures[0].data.push_back(0);
    Check(!tagform::SameTags(a, b), "same: another picture");
    b = a;
    b.pictures[0].type = L"Artist";
    Check(!tagform::SameTags(a, b), "same: another picture type");
    b = a;
    b.pictures[0].description = L"other";
    Check(!tagform::SameTags(a, b), "same: another picture description");
    tags::Info two = a, twoOther = a;
    two.pictures = {Picture(L"Other", Jpeg()), Picture(L"Other", Jpeg())};
    twoOther.pictures = {Picture(L"Other", Jpeg()), Picture(L"Other", Png())};
    Check(!tagform::SameTags(two, twoOther) && tagform::SameTags(two, two), "same: two equal pictures are two, not one");
    b = a;
    b.format = L"FLAC";
    b.audio.lengthMs = 1;
    b.readOnly = true;
    Check(tagform::SameTags(a, b), "same: the format, the audio properties and the attribute are not tags");
}

void Lists() {
    const tags::Field many = Field(L"X", {L"a", L"b\nc", L"d\r\ne"});
    Expect(tagform::Summary(many) == L"a; b c; d e", "summary: values joined, line breaks as spaces", tagform::Summary(many));
    Expect(tagform::Summary(Field(L"X", {L"tab\there"})) == L"tab here", "summary: tabs as spaces", tagform::Summary(Field(L"X", {L"tab\there"})));
    const std::wstring longText(500, L'x');
    const std::wstring summary = tagform::Summary(Field(L"X", {longText}));
    Check(summary.size() == 200 && summary.back() == L'\u2026', "summary: shortened to 200 characters with an ellipsis");
    std::wstring pair(198, L'a');
    pair += L"\U0001F3B5zzz";
    const std::wstring cut = tagform::Summary(Field(L"X", {pair}));
    Check(!IsLoneSurrogate(cut) && cut.back() == L'\u2026', "summary: an emoji at the cut goes whole or not at all");
    Check(tagform::Summary(Field(L"X", {L"short"})) == L"short", "summary: a short value as it is");

    Expect(tagform::ValuesText(many) == L"a\r\nb c\r\nd e", "values text: one value per line", tagform::ValuesText(many));
    const std::vector<std::wstring> values = tagform::ParseValues(L" a \r\n\r\n b\n a \nc\rd ");
    Check(values.size() == 4 && values[0] == L"a" && values[1] == L"b" && values[2] == L"c" && values[3] == L"d", "values: trimmed, empty and repeated lines dropped");
    Check(tagform::ParseValues(L"").empty() && tagform::ParseValues(L" \r\n \n").empty(), "values: nothing typed, nothing kept");
    std::wstring lines;
    for (int i = 0; i < 100; ++i) lines += L"line " + std::to_wstring(i) + L"\r\n";
    Check(tagform::ParseValues(lines).size() == tags::kMaxValues, "values: no more lines than a field holds");
    std::wstring huge(tags::kMaxValueChars - 1, L'a');
    huge += L"\U0001F3B5";
    const std::vector<std::wstring> clipped = tagform::ParseValues(huge);
    Check(clipped.size() == 1 && !IsLoneSurrogate(clipped[0]), "values: a long line is cut before a surrogate pair too");
}

void OtherFields() {
    tagform::Form form;
    size_t index = 99;
    Check(tagform::SetOther(form, L"my field", L"one\r\ntwo", index) == tagform::SetResult::Added && index == 0 && form.other.size() == 1, "other: a field is added");
    Expect(form.other[0].name == L"MY FIELD" && form.other[0].values.size() == 2, "other: its name is normalized", form.other[0].name);
    Check(tagform::SetOther(form, L"Second", L"x", index) == tagform::SetResult::Added && index == 1, "other: the next field is the next row");
    Check(tagform::SetOther(form, L"  My Field ", L"new", index) == tagform::SetResult::Replaced && index == 0 && form.other.size() == 2 && form.other[0].values.size() == 1 &&
              form.other[0].values[0] == L"new",
          "other: the same name, whatever the case, replaces the values in place");
    index = 99;
    Check(tagform::SetOther(form, L"", L"x", index) == tagform::SetResult::InvalidName && tagform::SetOther(form, L"a=b", L"x", index) == tagform::SetResult::InvalidName &&
              tagform::SetOther(form, L"a~b", L"x", index) == tagform::SetResult::InvalidName && tagform::SetOther(form, std::wstring(65, L'N'), L"x", index) == tagform::SetResult::InvalidName &&
              tagform::SetOther(form, L"caf\u00E9", L"x", index) == tagform::SetResult::InvalidName && tagform::SetOther(form, L"\u30C7\u30E5\u30A2", L"x", index) == tagform::SetResult::InvalidName,
          "other: a name must be 1 to 64 printable ASCII characters without = or ~");
    Check(tagform::SetOther(form, std::wstring(64, L'N'), L"x", index) == tagform::SetResult::Added, "other: a name of 64 characters is accepted");
    Check(tagform::SetOther(form, L"title", L"x", index) == tagform::SetResult::Reserved && tagform::SetOther(form, L"Artist", L"x", index) == tagform::SetResult::Reserved &&
              tagform::SetOther(form, L"lyrics", L"x", index) == tagform::SetResult::Reserved,
          "other: the fields of a box are edited in the box");
    Check(tagform::SetOther(form, L"Empty", L" \r\n \n", index) == tagform::SetResult::NoValue, "other: a field needs a value");
    Check(index == form.other.size() - 1 + 0 || index == 2, "other: a refused field leaves the row alone");
    Check(tagform::SetOther(form, L"Unicode value", L"\u30C7\u30E5\u30A2\r\n\U0001F3B5\r\n\u062F\u0648\u0627", index) == tagform::SetResult::Added && form.other.back().values.size() == 3,
          "other: values in every script");

    tagform::Form full;
    size_t added = 0;
    for (; added < tags::kMaxFields; ++added) {
        const tagform::SetResult result = tagform::SetOther(full, L"F" + std::to_wstring(added), L"v", index);
        if (result != tagform::SetResult::Added) break;
    }
    Check(added == tags::kMaxFields - tagform::kSlotCount, "other: the boxes and the other fields together fill the 512 fields the engine accepts");
    Check(tagform::SetOther(full, L"One more", L"v", index) == tagform::SetResult::Full, "other: no field beyond the limit");
    Check(tagform::SetOther(full, L"F0", L"changed", index) == tagform::SetResult::Replaced && index == 0, "other: a field can still be changed when the list is full");
    tags::Info all = tagform::Collect(full, tagform::Texts{});
    Check(all.fields.size() == tags::kMaxFields - tagform::kSlotCount, "other: the whole list goes back into the tags");
}

void Pictures() {
    tagform::Form form;
    size_t index = 99;
    Check(tagform::AddPicture(form, Jpeg(), L"Front Cover", index) == tagform::PictureResult::Added && index == 0 && form.pictures[0].mime == L"image/jpeg", "picture: a JPEG");
    Check(tagform::AddPicture(form, Png(), L"Back Cover", index) == tagform::PictureResult::Added && index == 1 && form.pictures[1].mime == L"image/png", "picture: a PNG goes last");
    Check(tagform::AddPicture(form, Gif(), L"Artist", index) == tagform::PictureResult::Added && form.pictures[2].mime == L"image/gif", "picture: a GIF");
    Check(tagform::AddPicture(form, Bmp(), L"Media", index) == tagform::PictureResult::Added && form.pictures[3].mime == L"image/bmp", "picture: a BMP");
    Check(tagform::AddPicture(form, Webp(), L"Illustration", index) == tagform::PictureResult::Added && form.pictures[4].mime == L"image/webp", "picture: a WebP");
    Check(tagform::AddPicture(form, Png(), L"Front Cover", index) == tagform::PictureResult::Added && index == 0 && form.pictures.size() == 6 && form.pictures[0].mime == L"image/png" &&
              form.pictures[1].mime == L"image/jpeg",
          "picture: a front cover goes first, a file may hold several");
    Check(tagform::AddPicture(form, Gif(), L"", index) == tagform::PictureResult::Added && index == 0 && form.pictures[0].type == L"Front Cover", "picture: no type is a front cover");

    Check(tagform::AddPicture(form, Bytes{}, L"Other", index) == tagform::PictureResult::NotAnImage, "picture: nothing is not a picture");
    Check(tagform::AddPicture(form, Bytes{'h', 'e', 'l', 'l', 'o', ' ', 'w', 'o', 'r', 'l', 'd', '!', '!', '!', '!', '!', '!', '!', '!', '!', '!', '!', '!', '!', '!', '!', '!', '!', '!', '!', '!', '!', '!', '!'},
                              L"Other", index) == tagform::PictureResult::NotAnImage,
          "picture: a text is not a picture");
    Bytes pngStart = Png();
    pngStart.resize(20);
    Check(tagform::AddPicture(form, pngStart, L"Other", index) == tagform::PictureResult::NotAnImage, "picture: a truncated header is not a picture");
    const size_t before = form.pictures.size();
    Check(before == 7, "picture: the refused ones were not added");
    Bytes big = Jpeg();
    big.resize(tags::kMaxPictureBytes + 1, 0);
    Check(tagform::AddPicture(form, std::move(big), L"Other", index) == tagform::PictureResult::TooLarge && form.pictures.size() == before, "picture: more than 16 MB is refused");
    Bytes limit = Jpeg();
    limit.resize(tags::kMaxPictureBytes, 0);
    tagform::Form roomy;
    Check(tagform::AddPicture(roomy, std::move(limit), L"Other", index) == tagform::PictureResult::Added, "picture: exactly 16 MB is accepted");

    while (form.pictures.size() < tags::kMaxPictures) tagform::AddPicture(form, Gif(), L"Other", index);
    Check(form.pictures.size() == tags::kMaxPictures, "picture: up to 16");
    Check(tagform::AddPicture(form, Gif(), L"Other", index) == tagform::PictureResult::Full && form.pictures.size() == tags::kMaxPictures, "picture: not a 17th");

    const tags::Info out = tagform::Collect(form, form.shown);
    Check(out.pictures.size() == tags::kMaxPictures, "picture: they all go back into the tags");

    Check(tagform::ImageKind(L"image/jpeg") == L"JPEG" && tagform::ImageKind(L"image/jpg") == L"JPEG" && tagform::ImageKind(L"image/png") == L"PNG" &&
              tagform::ImageKind(L"image/gif") == L"GIF" && tagform::ImageKind(L"image/bmp") == L"BMP" && tagform::ImageKind(L"image/webp") == L"WebP",
          "image kind: the five formats");
    Expect(tagform::ImageKind(L"image/tiff") == L"TIFF" && tagform::ImageKind(L"avif") == L"AVIF" && tagform::ImageKind(L"").empty(), "image kind: any other mime type is shown in capitals", tagform::ImageKind(L"image/tiff"));

    tags::Picture picture = Picture(L"Front Cover", Jpeg());
    picture.mime = L"image/jpeg";
    Expect(tagform::PictureFileName(picture) == L"Front Cover.jpg", "file name: type and extension", tagform::PictureFileName(picture));
    picture.mime = L"image/png";
    picture.type = L"Back/Cover: \"x\"?";
    Expect(tagform::PictureFileName(picture) == L"Back_Cover_ _x__.png", "file name: no character a name cannot hold", tagform::PictureFileName(picture));
    picture.type.clear();
    picture.mime = L"image/webp";
    Expect(tagform::PictureFileName(picture) == L"Cover.webp", "file name: no type", tagform::PictureFileName(picture));
    picture.mime = L"image/x-unknown";
    Expect(tagform::PictureFileName(picture) == L"Cover.img", "file name: unknown format", tagform::PictureFileName(picture));
    picture.type = L"Tab\tname";
    Expect(tagform::PictureFileName(picture) == L"Tab_name.img", "file name: control characters", tagform::PictureFileName(picture));
}

void Sizes() {
    const struct {
        std::uint64_t bytes;
        const wchar_t* text;
    } rows[] = {{0, L"0 B"},          {1, L"1 B"},           {1023, L"1023 B"},       {1024, L"1 KB"},        {1536, L"2 KB"},        {86016, L"84 KB"},
                {1048063, L"1023 KB"}, {1048064, L"1.0 MB"}, {1048575, L"1.0 MB"},    {1048576, L"1.0 MB"},   {1258291, L"1.2 MB"},   {16ull << 20, L"16.0 MB"},
                {5ull << 30, L"5120.0 MB"}};
    for (const auto& row : rows) Expect(tagform::FormatSize(row.bytes) == row.text, "size: formatted for the picture details", tagform::FormatSize(row.bytes));
}

// A small WAV file (PCM, 8 kHz, mono, 0.1 s): every tag engine supports its tags, and the chunks are easy to write.
void WriteWav(const fs::path& path) {
    Bytes data;
    const std::uint32_t samples = 800;
    Put(data, "RIFF");
    Le32(data, 36 + samples * 2);
    Put(data, "WAVEfmt ");
    Le32(data, 16);
    Le16(data, 1);
    Le16(data, 1);
    Le32(data, 8000);
    Le32(data, 16000);
    Le16(data, 2);
    Le16(data, 16);
    Put(data, "data");
    Le32(data, samples * 2);
    data.resize(data.size() + samples * 2, 0);
    std::ofstream(path, std::ios::binary).write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
}

Bytes ReadAll(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    return Bytes(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

// The editor and the engine together: what the dialog does when the user opens a file, types, and saves.
void WithTheEngine(const fs::path& folder) {
    const fs::path file = folder / L"\u30C7\u30E5\u30A2 \u30FB \U0001F3B5 song.wav";
    WriteWav(file);
    tags::Info info;
    const tags::Status first = tags::Read(file, info);
    Check(first == tags::Status::Ok && info.format == L"WAV" && info.fields.empty(), "engine: a WAV file without tags is read");

    // The first tags and a cover.
    tagform::Form form = tagform::Load(info);
    tagform::Texts texts = form.shown;
    texts[tagform::kTitle] = L"\u30C7\u30E5\u30A2 \U0001F3B5 Title";
    texts[tagform::kArtist] = L"Dua Lipa; \u062F\u0648\u0627 \u0644\u064A\u0628\u0627";
    texts[tagform::kAlbum] = L"Future Nostalgia";
    texts[tagform::kTrack] = L"3";
    texts[tagform::kComment] = L"first line\r\nsecond line";
    texts[tagform::kLyrics] = L"\u0924\u0941\u092E\r\nline";
    size_t index = 0;
    Check(tagform::SetOther(form, L"My Custom Field", L"alpha\r\nbeta", index) == tagform::SetResult::Added, "engine: a custom field");
    Check(tagform::AddPicture(form, Png(), L"Front Cover", index) == tagform::PictureResult::Added, "engine: a cover");
    const tags::Info toWrite = tagform::Collect(form, texts);
    const tags::WriteResult written = tags::Write(file, toWrite);
    Check(written.status == tags::Status::Ok && written.rejected.empty(), "engine: the tags are written");

    tags::Info back;
    Check(tags::Read(file, back) == tags::Status::Ok, "engine: the file is read again");
    Expect(Joined(Find(back, L"TITLE")) == L"\u30C7\u30E5\u30A2 \U0001F3B5 Title", "engine: Unicode title", Joined(Find(back, L"TITLE")));
    Expect(Joined(Find(back, L"ARTIST")) == L"Dua Lipa|\u062F\u0648\u0627 \u0644\u064A\u0628\u0627", "engine: two artists", Joined(Find(back, L"ARTIST")));
    Expect(Joined(Find(back, L"ALBUM")) == L"Future Nostalgia" && Joined(Find(back, L"TRACKNUMBER")) == L"3", "engine: album and track", Joined(Find(back, L"ALBUM")));
    Expect(Joined(Find(back, L"COMMENT")) == L"first line\nsecond line", "engine: a comment with two lines", Joined(Find(back, L"COMMENT")));
    Expect(Joined(Find(back, L"MY CUSTOM FIELD")) == L"alpha|beta", "engine: the custom field and its two values", Joined(Find(back, L"MY CUSTOM FIELD")));
    Check(back.pictures.size() == 1 && back.pictures[0].type == L"Front Cover" && back.pictures[0].data == Png(), "engine: the cover");
    Check(tagform::SameTags(back, toWrite), "engine: what is read is what was written");

    // Open and save without touching anything: the file is not rewritten.
    const Bytes before = ReadAll(file);
    const tagform::Form reopened = tagform::Load(back);
    const tags::Info same = tagform::Collect(reopened, reopened.shown);
    Check(tagform::SameTags(same, back), "engine: reopening and saving gives the same tags");
    const tags::WriteResult unchanged = tags::Write(file, same);
    Check(unchanged.status == tags::Status::Ok && ReadAll(file) == before, "engine: saving unchanged tags leaves the file as it was");

    // Edit one box, remove the cover and the custom field.
    tagform::Form second = tagform::Load(back);
    tagform::Texts more = second.shown;
    more[tagform::kTitle] = L"Only the title changed";
    second.pictures.clear();
    second.other.clear();
    const tags::Info edited = tagform::Collect(second, more);
    Check(tags::Write(file, edited).status == tags::Status::Ok, "engine: the second save");
    tags::Info last;
    Check(tags::Read(file, last) == tags::Status::Ok && Joined(Find(last, L"TITLE")) == L"Only the title changed" && Joined(Find(last, L"ALBUM")) == L"Future Nostalgia" &&
              last.pictures.empty() && !Find(last, L"MY CUSTOM FIELD") && Joined(Find(last, L"ARTIST")) == Joined(Find(back, L"ARTIST")),
          "engine: one box changed, the cover and the custom field removed, the rest as it was");

    // Emptying every box leaves a file without tags.
    tagform::Form third = tagform::Load(last);
    third.other.clear();
    const tags::Info none = tagform::Collect(third, tagform::Texts{});
    Check(none.fields.empty() && none.pictures.empty(), "engine: every box emptied");
    Check(tags::Write(file, none).status == tags::Status::Ok, "engine: the tags are removed");
    tags::Info cleared;
    Check(tags::Read(file, cleared) == tags::Status::Ok && cleared.fields.empty() && cleared.pictures.empty(), "engine: the file has no tags any more");
}

} // namespace

int wmain() {
    const fs::path folder = fs::temp_directory_path() / (L"maximus-tagform-" + std::to_wstring(GetCurrentProcessId()));
    std::error_code ignored;
    fs::remove_all(folder, ignored);
    fs::create_directories(folder);

    Slots();
    DisplayAndParse();
    LoadAndCollect();
    Comparison();
    Lists();
    OtherFields();
    Pictures();
    Sizes();
    WithTheEngine(folder);

    fs::remove_all(folder, ignored);
    if (g_failures) {
        std::fprintf(stderr, "[FAIL TagForm] %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("[OK TagForm] boxes, parsing, collect, comparison, other fields, pictures and sizes verified, and the chain with the tag engine on a WAV file.\n");
    return 0;
}
