// Offline test of the file formats the player reads: subtitles (SubRip, WebVTT, SBV, SubViewer, ASS/SSA, MicroDVD, SAMI,
// TTML), text encodings, playlists (M3U, PLS, ASX, XSPF, JSPF, WPL, ZPL, SMIL, B4S, CUE, MPCPL), links with spaces, accents and
// international names, the XML reader of the UPnP devices, the lyrics that come with a file, and the lists of extensions.
#include <windows.h>

#include "Casting.h"
#include "Karaoke.h"
#include "Lyrics.h"
#include "MediaFormats.h"
#include "MediaLinks.h"
#include "NetworkMedia.h"
#include "Subtitles.h"
#include "UnicodeText.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace cast = maximus_studio::cast;
namespace formats = maximus_studio::formats;
namespace karaoke = maximus_studio::karaoke;
namespace lyrics = maximus_studio::lyrics;
namespace media = maximus_studio::media;
namespace net = maximus_studio::net;
namespace netmedia = maximus_studio::netmedia;
namespace subtitles = maximus_studio::subtitles;
namespace text = maximus_studio::text;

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

bool Near(double a, double b) { return std::abs(a - b) < 0.0015; }

std::string Bytes(UINT codePage, std::wstring_view wide) {
    if (wide.empty()) return {};
    const int size = WideCharToMultiByte(codePage, 0, wide.data(), static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<size_t>(size), '\0');
    WideCharToMultiByte(codePage, 0, wide.data(), static_cast<int>(wide.size()), out.data(), size, nullptr, nullptr);
    return out;
}

std::string Utf16(std::wstring_view wide, bool big, bool bom) {
    std::string out;
    if (bom) out += big ? "\xFE\xFF" : "\xFF\xFE";
    for (const wchar_t c : wide) {
        const char low = static_cast<char>(c & 0xFF), high = static_cast<char>(c >> 8);
        out += big ? high : low;
        out += big ? low : high;
    }
    return out;
}

std::wstring Joined(const media::Playlist& list) {
    std::wstring out;
    for (const auto& entry : list.entries) out += (out.empty() ? L"" : L" | ") + entry.title + L" <" + entry.url + L">";
    return out;
}

void Subtitles() {
    const auto ass = subtitles::Parse(LR"([Script Info]
Title: x

[V4+ Styles]
Format: Name, Fontname, Fontsize
Style: Default,Arial,20

[Events]
Format: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text
Dialogue: 0,0:00:01.00,0:00:03.50,Default,,0,0,0,,{\i1}Hello{\i0}\Nworld, with commas
Comment: 0,0:00:04.00,0:00:05.00,Default,,0,0,0,,not shown
Dialogue: 0,0:00:06.00,0:00:08.00,Default,,0,0,0,,{\pos(1,2)}Second\hline
)");
    Check(ass.size() == 2 && Near(ass[0].start, 1.0) && Near(ass[0].end, 3.5) && ass[0].text == L"Hello\nworld, with commas" &&
              Near(ass[1].start, 6.0) && ass[1].text == L"Second line",
          "ASS: the Dialogue lines, the commas of the text, \\N, override blocks, comments left out");
    const auto ssa = subtitles::Parse(LR"([Script Info]
ScriptType: v4.00

[Events]
Format: Marked, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text
Dialogue: Marked=0,0:00:01.50,0:00:02.00,Default,,0000,0000,0000,,Hi
)");
    Check(ssa.size() == 1 && Near(ssa[0].start, 1.5) && Near(ssa[0].end, 2.0) && ssa[0].text == L"Hi", "SSA: the Marked column");

    const auto sbv = subtitles::Parse(L"0:00:01.000,0:00:04.000\r\nHello\r\nworld\r\n\r\n0:00:05.000,0:00:07.500\r\nSecond\r\n");
    Check(sbv.size() == 2 && Near(sbv[0].start, 1.0) && Near(sbv[0].end, 4.0) && sbv[0].text == L"Hello\nworld" && Near(sbv[1].end, 7.5),
          "SBV (YouTube)");
    const auto viewer = subtitles::Parse(
        L"[INFORMATION]\n[TITLE]x\n[END INFORMATION]\n[SUBTITLE]\n[COLF]&HFFFFFF,[STYLE]no,[SIZE]18,[FONT]Arial\n"
        L"00:00:01.00,00:00:03.00\nHello[br]world\n\n00:00:04.00,00:00:05.00\nSecond\n");
    Check(viewer.size() == 2 && Near(viewer[0].end, 3.0) && viewer[0].text == L"Hello\nworld" && viewer[1].text == L"Second",
          "SubViewer 2: [br] is a line break");
    const auto dvd = subtitles::Parse(L"{1}{1}25.000\n{25}{75}Hello|world\n{100}{}Second\n");
    Check(dvd.size() == 2 && Near(dvd[0].start, 1.0) && Near(dvd[0].end, 3.0) && dvd[0].text == L"Hello\nworld" && Near(dvd[1].start, 4.0) &&
              dvd[1].text == L"Second",
          "MicroDVD: frames at the rate that the first line gives, | breaks a line");
    const auto plainDvd = subtitles::Parse(L"{24}{48}One\n");
    Check(plainDvd.size() == 1 && Near(plainDvd[0].start, 24 / 23.976), "MicroDVD: 23.976 images per second without a rate");
    const auto sami = subtitles::Parse(
        L"<SAMI><HEAD><STYLE TYPE=\"text/css\"><!-- P {margin:2pt;} .ENCC {Name:English;lang:en-US;} --></STYLE></HEAD><BODY>\n"
        L"<SYNC Start=1000><P Class=ENCC>Hello<br>world\n<SYNC Start=3500><P Class=ENCC>&nbsp;\n"
        L"<SYNC Start=6000><P Class=ENCC>Second &amp; last\n</BODY></SAMI>");
    Check(sami.size() == 2 && Near(sami[0].start, 1.0) && Near(sami[0].end, 3.5) && sami[0].text == L"Hello\nworld" && Near(sami[1].start, 6.0) &&
              sami[1].text == L"Second & last",
          "SAMI: a cue lasts until the next SYNC, &nbsp; clears the screen");
    const auto ttml = subtitles::Parse(
        L"<?xml version=\"1.0\" encoding=\"utf-8\"?><tt xmlns=\"http://www.w3.org/ns/ttml\" xml:lang=\"en\"><body><div>\n"
        L"<p begin=\"00:00:01.000\" end=\"00:00:03.000\">Hello<br/>world</p>\n"
        L"<p begin=\"5s\" dur=\"2.5s\"><span>Offset</span> &amp; times</p>\n</div></body></tt>");
    Check(ttml.size() == 2 && Near(ttml[0].start, 1.0) && ttml[0].text == L"Hello\nworld" && Near(ttml[1].start, 5.0) && Near(ttml[1].end, 7.5) &&
              ttml[1].text == L"Offset & times",
          "TTML: clock and offset times, <br/>, spans, entities");
    const auto prefixed = subtitles::Parse(
        L"<tt:tt xmlns:tt=\"http://www.w3.org/ns/ttml\"><tt:body><tt:div><tt:p begin=\"1.5s\" end=\"2s\">Prefixed</tt:p></tt:div></tt:body></tt:tt>");
    Check(prefixed.size() == 1 && prefixed[0].text == L"Prefixed", "TTML in a namespace prefix");

    // Hostile and degenerate inputs: nothing found, quickly.
    const auto started = std::chrono::steady_clock::now();
    const std::wstring flood(200000, L'<');
    std::wstring nested;
    for (int i = 0; i < 20000; ++i) nested += L"<p begin=\"1s\">";
    std::wstring ampersands(200000, L'&');
    const size_t found = subtitles::Parse(flood).size() + subtitles::Parse(nested).size() + subtitles::Parse(ampersands).size() +
                         subtitles::Parse(L"").size() + subtitles::Parse(L"{1}{2}").size() + subtitles::Parse(L"Dialogue:").size();
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
    Check(found <= 2 && seconds < 5.0, "subtitle parsers survive floods of markup in linear time");
}

void Encodings() {
    const std::wstring sentences[][2] = {
        {L"1251", L"Привет, мир! Это тестовое предложение на русском языке для проверки кодировки."},
        {L"1253", L"Γεια σου κόσμε! Αυτή είναι μια δοκιμαστική πρόταση στα ελληνικά για έλεγχο."},
        {L"1255", L"שלום עולם! זהו משפט לבדיקה בעברית כדי לוודא שהקידוד מזוהה כראוי."},
        {L"1256", L"مرحبا بالعالم! هذه جملة تجريبية باللغة العربية للتحقق من الترميز الصحيح."},
        {L"932", L"こんにちは世界！これは文字コードを確認するための日本語のテスト文です。"},
        {L"936", L"你好，世界！这是一个用于检查字符编码的简体中文测试句子，谢谢。"},
        {L"950", L"你好，世界！這是一個用於檢查字元編碼的繁體中文測試句子，謝謝。"},
        {L"949", L"안녕하세요, 세계! 이것은 문자 인코딩을 확인하기 위한 한국어 시험 문장입니다."},
        {L"1250", L"Zażółć gęślą jaźń! To jest zdanie testowe w języku polskim do sprawdzenia kodowania."},
    };
    for (const auto& [page, sentence] : sentences) {
        // A subtitle file or a playlist is many lines of the language, which is what the detectors need.
        std::wstring body;
        for (int line = 0; line < 8; ++line) body += sentence + L"\r\n";
        const std::string bytes = Bytes(static_cast<UINT>(std::stoi(page)), body);
        const std::wstring decoded = text::DecodeBytes(bytes);
        Expect(decoded == body, "a file in a legacy code page is decoded", L"code page " + page + L": " + decoded.substr(0, 80));
        Expect(subtitles::DecodeText(bytes) == body, "the subtitle reader decodes it too", L"code page " + page);
    }
    const std::wstring accents = L"Café crème brûlée — « déjà vu » ñandú";
    Check(text::DecodeBytes(Bytes(CP_UTF8, accents)) == accents && text::DecodeBytes("\xEF\xBB\xBF" + Bytes(CP_UTF8, accents)) == accents &&
              text::DecodeBytes(Utf16(accents, false, true)) == accents && text::DecodeBytes(Utf16(accents, true, true)) == accents &&
              text::DecodeBytes(Utf16(accents, false, false)) == accents && text::DecodeBytes(Utf16(accents, true, false)) == accents,
          "UTF-8, UTF-16 with and without a byte order mark");
    Check(text::DecodeBytes("").empty() && text::DecodeBytes("plain ASCII text") == L"plain ASCII text" &&
              text::DecodeBytes(std::string("a\0b", 3)).size() == 3,
          "empty, ASCII and NUL bytes");
    Check(text::DecodeBytes(std::string("\xFF\xFE\x41\x00\x42", 5)) == L"A" && text::DecodeBytes("\xFF\xFE\x41").empty(),
          "an odd byte at the end of UTF-16 text is dropped");
    Check(text::DecodeEntities(L"Don&#39;t &#x4E2D; &#x1F600; &amp;lt; &eacute; &bogus; &#xD800; &#0; &", false) == L"Don't \u4E2D \U0001F600 &lt; &eacute; &bogus; &#xD800; &#0; &" &&
              text::DecodeEntities(L"&eacute;&hellip;&ndash;", true) == L"\u00E9\u2026\u2013" && text::DecodeEntities(L"&amp", true) == L"&amp",
          "character references: numeric, predefined, HTML names, invalid ones left as written");
    const auto started = std::chrono::steady_clock::now();
    const std::wstring flood(500000, L'&');
    Check(text::DecodeEntities(flood, true).size() == flood.size() && std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count() < 2.0,
          "a flood of ampersands is decoded in linear time");
}

void Playlists() {
    const auto wpl = media::ParsePlaylist(
        LR"(<?wpl version="1.0"?><smil><head><title>x</title></head><body><seq><media src="a.mp3"/><media src="http://h.example/b.mp3"/><media src="sub\c d.mp3"/></seq></body></smil>)",
        L"C:\\Listes\\l.wpl");
    Check(wpl.entries.size() == 3 && wpl.entries[0].url == L"C:\\Listes\\a.mp3" && wpl.entries[1].url == L"http://h.example/b.mp3" &&
              wpl.entries[2].url == L"C:\\Listes\\sub\\c d.mp3",
          "WPL: relative files resolved against the list, web links kept");
    const auto zpl = media::ParsePlaylist(
        LR"(<?zpl version="2.0"?><smil><body><seq><media src="a.mp3" trackTitle="Une chanson &amp; Co" trackArtist="Artiste"/></seq></body></smil>)",
        L"C:\\Listes\\l.zpl");
    Check(zpl.entries.size() == 1 && zpl.entries[0].url == L"C:\\Listes\\a.mp3", "ZPL");
    const auto smil = media::ParsePlaylist(
        LR"(<smil><body><seq><audio src="http://h.example/a.mp3" title="Radio"/><video src="clip.mp4"/><img src="x.png"/></seq></body></smil>)",
        L"https://h.example/dir/l.smil");
    Check(smil.entries.size() >= 2 && smil.entries[0].url == L"http://h.example/a.mp3" && smil.entries[1].url == L"https://h.example/dir/clip.mp4",
          "SMIL: audio and video elements, relative to the list address");
    const auto b4s = media::ParsePlaylist(
        LR"(<?xml version="1.0" encoding="UTF-8" standalone="yes"?><WinampAbstractedPlaylist><playlist num_entries="2" label="x">)"
        LR"(<entry Playstring="file:C:\Music\a.mp3"><Name>Artist - A</Name></entry><entry Playstring="http://h.example/stream"><Name>Radio &amp; Co</Name></entry></playlist></WinampAbstractedPlaylist>)",
        L"C:\\x.b4s");
    Check(b4s.entries.size() == 2 && b4s.entries[0].url == L"C:\\Music\\a.mp3" && b4s.entries[0].title == L"Artist - A" &&
              b4s.entries[1].url == L"http://h.example/stream" && b4s.entries[1].title == L"Radio & Co",
          "B4S (Winamp): file:C:\\path and web entries");
    const auto jspf = media::ParsePlaylist(
        LR"({"playlist":{"title":"x","track":[{"location":["http://h.example/a.mp3"],"title":"A","creator":"Art"},{"location":["b.ogg"]},{"title":"no location"}]}})",
        L"https://h.example/dir/l.jspf");
    Expect(jspf.entries.size() == 2 && jspf.entries[0].url == L"http://h.example/a.mp3" && jspf.entries[0].title == L"A" &&
               jspf.entries[1].url == L"https://h.example/dir/b.ogg",
           "JSPF", Joined(jspf));
    const auto cue = media::ParsePlaylist(
        L"PERFORMER \"Artist\"\r\nTITLE \"Album\"\r\nFILE \"disc one.flac\" WAVE\r\n  TRACK 01 AUDIO\r\n    TITLE \"One\"\r\n    INDEX 01 00:00:00\r\n"
        L"  TRACK 02 AUDIO\r\n    TITLE \"Two\"\r\n    INDEX 01 03:20:00\r\nFILE \"disc2.wav\" WAVE\r\n  TRACK 03 AUDIO\r\n    INDEX 01 00:00:00\r\n"
        L"FILE \"image.bin\" BINARY\r\n  TRACK 04 MODE1/2352\r\n    INDEX 01 00:00:00\r\n",
        L"C:\\Music\\album.cue");
    Check(cue.entries.size() == 2 && cue.entries[0].url == L"C:\\Music\\disc one.flac" && cue.entries[1].url == L"C:\\Music\\disc2.wav",
          "CUE: one entry per audio file, disc images left out");
    const auto mpcpl = media::ParsePlaylist(
        L"MPCPLAYLIST\r\n1,type,0\r\n1,filename,C:\\Music\\a.mp3\r\n2,type,0\r\n2,filename,http://h.example/b.mp3\r\n3,type,1\r\n3,filename,C:\\x\\sub.srt\r\n",
        L"C:\\l.mpcpl");
    Check(mpcpl.entries.size() >= 2 && mpcpl.entries[0].url == L"C:\\Music\\a.mp3" && mpcpl.entries[1].url == L"http://h.example/b.mp3", "MPCPL");

    // Line ends, headers and notations of the lists that exist in the wild.
    const auto mac = media::ParsePlaylist(L"#EXTM3U\r#EXTINF:12,Chanson\rhttp://h.example/a.mp3\r#EXTINF:-1,Radio\rhttp://h.example/b\r", {});
    Check(mac.entries.size() == 2 && mac.entries[0].title == L"Chanson" && mac.entries[1].url == L"http://h.example/b", "M3U with CR line ends (old Mac)");
    const auto pipe = media::ParsePlaylist(L"#EXTM3U\n#EXTINF:-1,Kodi\nhttp://h.example/a.m3u8|User-Agent=Mozilla&Referer=http://x.example/\n", {});
    Check(pipe.entries.size() == 1 && pipe.entries[0].url == L"http://h.example/a.m3u8", "Kodi lists: the |headers suffix is not part of the link");
    const auto accents = media::ParsePlaylist(L"#EXTM3U\nhttp://h.example/Chansons d'été/é ü.mp3\n", {});
    Check(accents.entries.size() == 1 && accents.entries[0].url == L"http://h.example/Chansons%20d'%C3%A9t%C3%A9/%C3%A9%20%C3%BC.mp3",
          "spaces and accents of a web address become %XX");
    Check(media::ParsePlaylist(L"<html><body>Not a list</body></html>", {}).entries.empty() &&
              media::ParsePlaylist(L"[InternetShortcut]\nURL=http://h.example/x\n", {}).entries.empty() &&
              media::ParsePlaylist(L"", {}).entries.empty() && media::ParsePlaylist(L"\x1\x2\x3", {}).entries.empty(),
          "text that is not a list gives no entry");
    const auto started = std::chrono::steady_clock::now();
    std::wstring hostile = L"<smil><body>";
    for (int i = 0; i < 30000; ++i) hostile += L"<media src=\"a";
    std::wstring cueFlood = L"FILE \"a.mp3\" WAVE\n";
    for (int i = 0; i < 30000; ++i) cueFlood += L"FILE \"";
    size_t count = media::ParsePlaylist(hostile, {}).entries.size() + media::ParsePlaylist(cueFlood, {}).entries.size() +
                   media::ParsePlaylist(std::wstring(300000, L'{'), {}).entries.size() +
                   media::ParsePlaylist(std::wstring(300000, L'['), {}).entries.size();
    Check(count < 100000 && std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count() < 5.0,
          "unterminated markup in a list is read in linear time");
}

void Links() {
    Check(media::NormalizeLink(L"  \"http://exemple.com/é a.mp3\" ") == L"http://exemple.com/%C3%A9%20a.mp3", "spaces and accents of a pasted link");
    Check(media::NormalizeLink(L"http://bücher.example/x") == L"http://xn--bcher-kva.example/x", "an international host name becomes punycode");
    Check(media::NormalizeLink(L"www.exemple.com/radio") == L"https://www.exemple.com/radio", "a bare domain gets https://");
    for (const wchar_t* file : {L"song.mp3", L"list.m3u8", L"film.mkv", L"clip.3gpp", L"x.dvr-ms", L"a.cue", L"b.b4s", L"c.wpl", L"s.sbv"}) {
        const std::wstring link = media::NormalizeLink(file);
        Expect(link == file && !media::IsWebLink(link), "a file name is not a domain", link);
    }
    Check(media::NormalizeLink(L"www.exemple.mov").starts_with(L"https://"), "mov is also a real domain extension");
    Check(media::ResolveLink(L"https://h.example/a/b/l.m3u8", L"../c d/é.ts") == L"https://h.example/a/c%20d/%C3%A9.ts" &&
              media::ResolveLink(L"C:\\Listes\\l.m3u", L"sub\\a.mp3") == L"C:\\Listes\\sub\\a.mp3",
          "relative links are resolved and encoded");
}

void Xml() {
    Check(cast::XmlUnescape(L"Don&#39;t &#x4E2D; <![CDATA[a & <b>]]> &amp; &bogus;") == L"Don't \u4E2D a & <b> & &bogus;",
          "XML text: numeric references, CDATA kept as text, unknown references left as written");
    Check(cast::XmlText(L"<root><!-- <friendlyName>Fake</friendlyName> --><friendlyName>Real</friendlyName></root>", L"friendlyName") == L"Real" &&
              cast::XmlText(L"<r><![CDATA[<friendlyName>Fake</friendlyName>]]><s:friendlyname> Real &amp; Co </s:friendlyname></r>", L"friendlyName") == L"Real & Co" &&
              cast::XmlText(L"<r><friendlyName/></r>", L"friendlyName").empty() && cast::XmlText(L"<r><a></r>", L"a").empty(),
          "XML elements: comments and CDATA skipped, prefixes and case ignored, empty and unterminated elements");
    cast::XmlElement element;
    Check(cast::NextXmlElement(L"<service note=\"a>b\" x='/'><serviceType>X</serviceType></service>", 0, {L"service"}, element) &&
              element.body == L"<serviceType>X</serviceType>" && cast::XmlAttribute(element.tag, L"note") == L"a>b" &&
              cast::XmlAttribute(element.tag, L"x") == L"/" && cast::XmlAttribute(element.tag, L"missing").empty(),
          "a '>' in an attribute value does not end the tag");
    Check(cast::NextXmlElement(L"<a><a>inner</a>outer</a><a>next</a>", 0, {L"a"}, element) && element.body == L"<a>inner</a>outer" &&
              cast::NextXmlElement(L"<a><a>inner</a>outer</a><a>next</a>", element.end, {L"a"}, element) && element.body == L"next",
          "elements of the same name nest");
    Check(!cast::NextXmlElement(L"<!-- never closed <a>x</a>", 0, {L"a"}, element) && !cast::NextXmlElement(L"<a>never closed", 0, {L"a"}, element) &&
              !cast::NextXmlElement(L"<a attr=\"", 0, {L"a"}, element) && !cast::NextXmlElement(L"", 0, {L"a"}, element),
          "unterminated markup finds nothing");
    const auto started = std::chrono::steady_clock::now();
    std::wstring deep;
    for (int i = 0; i < 100000; ++i) deep += L"<a>";
    const bool none = !cast::NextXmlElement(deep, 0, {L"a"}, element) && !cast::NextXmlElement(std::wstring(100000, L'<'), 0, {L"a"}, element);
    Check(none && std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count() < 3.0, "a flood of openings is read in linear time");

    cast::Renderer renderer;
    const bool described = cast::ParseDescription(
        L"<root><device><friendlyName>TV &#39;Salon&#39;</friendlyName><!-- <service><serviceType>urn:schemas-upnp-org:service:AVTransport:1</serviceType>"
        L"<controlURL>/fake</controlURL></service> --><serviceList><service xmlns=\"x\" id=\"1\"><serviceType>urn:schemas-upnp-org:service:AVTransport:1"
        L"</serviceType><controlURL>/real</controlURL></service></serviceList></device></root>",
        L"http://192.168.1.20:49152/d.xml", renderer);
    Check(described && renderer.name == L"TV 'Salon'" && renderer.control == L"http://192.168.1.20:49152/real",
          "a device description with comments, attributes on <service> and character references");

    const auto objects = netmedia::ParseDidl(
        L"<DIDL-Lite xmlns=\"urn:schemas-upnp-org:metadata-1-0/DIDL-Lite/\" xmlns:dc=\"http://purl.org/dc/elements/1.1/\" "
        L"xmlns:upnp=\"urn:schemas-upnp-org:metadata-1-0/upnp/\"><!-- <item id=\"fake\"><res protocolInfo=\"http-get:*:audio/mpeg:*\">http://h/fake.mp3</res></item> -->"
        L"<item id=\"1\" parentID=\"0\"><dc:title>Don&#39;t Stop</dc:title><upnp:artist><![CDATA[AC/DC & Co]]></upnp:artist>"
        L"<upnp:class>object.item.audioItem.musicTrack</upnp:class><res protocolInfo=\"http-get:*:audio/mpeg:*\" duration=\"0:03:00\">http://h/a.mp3?x=1&amp;y=2</res></item>"
        L"<container id=\"c&gt;1\" parentID=\"0\"><dc:title>Rock</dc:title></container></DIDL-Lite>");
    Check(objects.size() == 2 && objects[0].title == L"Don't Stop" && objects[0].artist == L"AC/DC & Co" && objects[0].url == L"http://h/a.mp3?x=1&y=2" &&
              Near(objects[0].duration, 180.0) && objects[1].folder && objects[1].node == L"c>1",
          "DIDL-Lite: numeric references, CDATA, comments, escaped addresses and attributes");
}

void LyricsNextToFiles() {
    namespace fs = std::filesystem;
    const fs::path folder = fs::temp_directory_path() / (L"maximus-lyrics-" + std::to_wstring(GetCurrentProcessId()));
    std::error_code error;
    fs::create_directories(folder, error);
    const auto write = [&](const wchar_t* name, const std::string& bytes) {
        std::ofstream(folder / name, std::ios::binary).write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    };
    const std::wstring lrc = L"[ar:Artiste]\n[00:01.00]Première ligne\n[00:05.50]Ça va très bien\n";
    write(L"utf8.lrc", "\xEF\xBB\xBF" + Bytes(CP_UTF8, lrc));
    write(L"utf16.lrc", Utf16(lrc, false, true));
    write(L"ansi.lrc", Bytes(1252, lrc));
    write(L"empty.lrc", "");
    write(L"huge.lrc", std::string((1u << 20) + 1, 'x'));
    for (const wchar_t* name : {L"utf8", L"utf16", L"ansi"}) {
        const std::wstring read = lyrics::ReadSidecar(folder / (std::wstring(name) + L".flac"));
        const auto parsed = lyrics::Parse(read);
        Check(parsed.synced && parsed.lines.size() == 2 && parsed.lines[0].text == L"Première ligne" && parsed.lines[1].ms == 5500,
              "the .lrc file next to a track is read in any usual encoding");
    }
    Check(lyrics::ReadSidecar(folder / L"empty.mp3").empty() && lyrics::ReadSidecar(folder / L"huge.mp3").empty() &&
              lyrics::ReadSidecar(folder / L"missing.mp3").empty() && lyrics::ReadSidecar(folder / L"utf8.lrc").empty() &&
              lyrics::ReadSidecar(folder).empty(),
          "no sidecar, an empty or oversized one, the file itself, a folder: nothing");
    fs::remove_all(folder, error);

    karaoke::Snapshot snapshot;
    karaoke::ProvideLyrics(L"Artiste", L"Titre de test", L"[00:01.00]Un\n[00:03.00]Deux\n");
    karaoke::Read(snapshot);
    Check(snapshot.status == karaoke::Status::Synced && snapshot.lyrics.synced && snapshot.lyrics.lines.size() == 2 && snapshot.song.title == L"Titre de test",
          "lyrics that come with the track are shown at once, without a search");
    karaoke::ProvideLyrics(L"Artiste", L"Autre titre", L"Paroles\nsans temps\n");
    karaoke::Read(snapshot);
    Check(snapshot.status == karaoke::Status::Plain && !snapshot.lyrics.synced && snapshot.lyrics.lines.size() == 2, "plain lyrics of a track");
    karaoke::ProvideLyrics(L"Artiste", L"Autre titre", L"   \n\n");
    karaoke::ProvideLyrics(L"Artiste", L"", L"[00:01.00]x");
    karaoke::Read(snapshot);
    Check(snapshot.status == karaoke::Status::Plain && snapshot.song.title == L"Autre titre", "empty lyrics and a track without title change nothing");
}

void Extensions() {
    const auto& all = formats::MediaExtensions();
    const auto has = [&](const wchar_t* ext) { return std::find(all.begin(), all.end(), ext) != all.end(); };
    for (const wchar_t* ext : {L"adts", L"mpa", L"weba", L"3gpp", L"3gp2", L"mp4v", L"m2t", L"wm", L"wtv", L"dvr-ms", L"3g2", L"vob", L"mka", L"amr", L"ec3"})
        Expect(has(ext), "the extension is offered", ext);
    Check(formats::IsVideoExtension(L"3gpp") && formats::IsVideoExtension(L".DVR-MS") && formats::IsVideoExtension(L"m2t") && !formats::IsVideoExtension(L"adts") &&
              !formats::IsVideoExtension(L"weba") && !formats::IsVideoExtension(L"mka"),
          "video and audio extensions");
    const std::wstring filter = formats::OpenFileFilter();
    Check(filter.find(L"*.3gpp;") != std::wstring::npos && filter.find(L"*.dvr-ms;") != std::wstring::npos && filter.find(L";*.cue;*.mpcpl") != std::wstring::npos,
          "the open dialog lists them");
    for (const std::wstring& ext : all) {
        const bool video = formats::IsVideoExtension(ext);
        const std::wstring mime = cast::MimeType(L"http://h.example/file." + ext, video);
        const bool fallback = video ? mime == L"video/mp4" : mime == L"audio/mpeg"; // what an unknown extension gets
        const bool legitimate = ext == L"mp3" || ext == L"mpa" || ext == L"mp4" || ext == L"mp4v" || ext == L"m4v";
        Expect(mime.starts_with(video ? L"video/" : L"audio/") && (legitimate || !fallback),
               "every extension has its own MIME type for the devices", ext + L" -> " + mime);
    }
}

} // namespace

int wmain() {
    const auto started = std::chrono::steady_clock::now();
    Subtitles();
    Encodings();
    Playlists();
    Links();
    Xml();
    LyricsNextToFiles();
    Extensions();
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
    if (g_failures) {
        std::fprintf(stderr, "%d check(s) failed\n", g_failures);
        return 1;
    }
    std::printf("[OK Formats] subtitles, encodings, playlists, links, XML reader and lyrics files verified in %.1f s\n", seconds);
    return 0;
}
