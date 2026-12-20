// Offline test of the radio update: the directory servers (the one that answered, failures, cancellation), the tested
// streams (a dead link, a web page, a playlist that announces the stream), the duplicates, the stations that moved and
// the ones that are lost. Every request is answered by a transport of this file: nothing leaves the computer.
#include "RadioUpdate.h"
#include "UnicodeText.h"

#include <atomic>
#include <cstdio>
#include <mutex>
#include <string>
#include <vector>

namespace iptv = maximus_studio::iptv;
namespace media = maximus_studio::media;
namespace net = maximus_studio::net;
namespace radio = maximus_studio::radio;

namespace {

int g_failures = 0;

void Check(bool ok, const char* what) {
    if (ok) return;
    std::fprintf(stderr, "FAIL: %s\n", what);
    ++g_failures;
}

std::string Narrow(const std::wstring& text) { return net::WideToUtf8(text); }

std::wstring Names(const std::vector<media::Station>& stations) {
    std::wstring joined;
    for (const media::Station& station : stations) joined += (joined.empty() ? L"" : L" | ") + station.name;
    return joined;
}

void Expect(bool ok, const char* what, const std::wstring& got) {
    if (ok) return;
    std::fprintf(stderr, "FAIL: %s (got: %s)\n", what, Narrow(got).c_str());
    ++g_failures;
}

std::mutex g_mutex;
std::vector<std::wstring> g_requests;
std::atomic<bool>* g_cancelOnTrigger = nullptr;

size_t Requests(std::wstring_view part) {
    std::lock_guard lock(g_mutex);
    size_t n = 0;
    for (const std::wstring& url : g_requests) n += url.find(part) != std::wstring::npos;
    return n;
}

void Forget() {
    std::lock_guard lock(g_mutex);
    g_requests.clear();
}

std::string Station(std::string_view uuid, std::string_view name, std::string_view url, std::string_view country = "FR", int ok = 1) {
    return "{\"stationuuid\":\"" + std::string(uuid) + "\",\"name\":\"" + std::string(name) + "\",\"url_resolved\":\"" + std::string(url) +
           "\",\"countrycode\":\"" + std::string(country) + "\",\"codec\":\"MP3\",\"bitrate\":128,\"lastcheckok\":" + std::to_string(ok) + "}";
}

std::string Array(const std::vector<std::string>& items) {
    std::string json = "[";
    for (size_t i = 0; i < items.size(); ++i) json += (i ? "," : "") + items[i];
    return json + "]";
}

// "\xFF\xFB": an MPEG audio frame header; ADTS for the AAC stream.
const std::string kMp3 = std::string("\xFF\xFB\x90\x00", 4) + std::string(600, '\x55');
const std::string kAac = std::string("\xFF\xF1\x50\x80", 4) + std::string(600, '\x21');

// What the radio directory answers (search paths: the part after the host).
std::string Directory(const std::wstring& path, DWORD& status) {
    if (path.starts_with(L"/json/stations/byuuid?uuids=")) {
        std::vector<std::string> records;
        const std::wstring list = path.substr(path.find(L'=') + 1);
        size_t from = 0;
        while (from <= list.size()) {
            size_t end = list.find(L',', from);
            if (end == std::wstring::npos) end = list.size();
            const std::string uuid = Narrow(list.substr(from, end - from));
            if (uuid.starts_with("move-")) records.push_back(Station(uuid, "Moved " + uuid, "http://ok.test/" + uuid + ".mp3"));
            else if (uuid == "same-1") records.push_back(Station(uuid, "Gone FM", "http://404.test/gone")); // the directory has the same dead link
            from = end + 1;
        }
        return Array(records);
    }
    if (path.find(L"name=Named%20FM&name_exact=true") != std::wstring::npos)
        return Array({Station("u-named", "Named FM", "http://ok.test/named.mp3"), Station("u-other", "Named FM Extra", "http://ok.test/extra.mp3")});
    if (path.find(L"name=Loose%20FM&name_exact=true") != std::wstring::npos) return "[]";
    if (path.find(L"name=Loose%20FM") != std::wstring::npos)
        return Array({Station("u-extra", "Loose FM Extra", "http://ok.test/loose-extra.mp3"), Station("u-loose", "Loose FM", "http://ok.test/loose.mp3")});
    if (path.find(L"name=") != std::wstring::npos) return "[]";
    if (path.find(L"tag=rock") != std::wstring::npos)
        return Array({Station("r1", "Rock One", "http://ok.test/a.mp3"),
                      Station("r2", "Rock Two", "http://404.test/b.mp3"),
                      Station("r3", "Rock Three", "http://html.test/c"),
                      Station("r4", "Rock Four", "http://pls.test/list.pls"),
                      Station("r5", "ROCK ONE", "http://ok.test/other.mp3"),
                      Station("r6", "Rock Six", "http://ok.test/six.mp3", "FR", 0),
                      Station("r7", "Rock Seven", "http://ok.test/b.aac"),
                      Station("r8", "Rock One", "http://ok.test/ca.mp3", "CA"),
                      Station("r9", "Rock Eight", "http://refused.test/x")});
    if (path.find(L"tag=world") != std::wstring::npos)
        return Array({Station("w1", "\xD0\xA0\xD0\xB0\xD0\xB4\xD0\xB8\xD0\xBE \xD0\xA0\xD0\xB5\xD0\xBA\xD0\xBE\xD1\x80\xD0\xB4", "http://ok.test/ru.mp3", "RU"),
                      Station("w2", "\xE3\x83\xA9\xE3\x82\xB8\xE3\x82\xAA\xE6\x97\xA5\xE6\x9C\xAC", "http://ok.test/jp.aac", "JP"),
                      Station("w3", "Caf\xC3\xA9 del Mar", "http://ok.test/cafe1.mp3", "ES"),
                      Station("w4", "Cafe\xCC\x81 DEL MAR", "http://ok.test/cafe2.mp3", "ES")});
    if (path.find(L"tag=trigger") != std::wstring::npos)
        return Array({Station("t1", "Trigger", "http://trigger.test/x"), Station("t2", "After", "http://ok.test/a.mp3")});
    if (path.find(L"tag=broken") != std::wstring::npos) return "<html>not json</html>";
    status = 404;
    return {};
}

HRESULT Transport(const net::HttpRequest& request, net::HttpResult& result) {
    {
        std::lock_guard lock(g_mutex);
        g_requests.push_back(request.url);
    }
    result = {};
    result.status = 200;
    const std::wstring& url = request.url;
    if (url.starts_with(L"https://")) {
        const size_t slash = url.find(L'/', 8);
        const std::wstring host = url.substr(8, slash - 8);
        if (host == L"down.fake") return HRESULT_FROM_WIN32(12029);
        if (host == L"busy.fake") {
            result.status = 503;
            return S_OK;
        }
        if (host.ends_with(L".fake")) {
            result.body = Directory(url.substr(slash), result.status);
            return S_OK;
        }
    }
    // A station is answered the same whether the link says http or https, in any case of the host: the cases are about the
    // links of the directory, not about the scheme.
    std::wstring plain = url;
    if (plain.starts_with(L"https://")) plain = L"http://" + plain.substr(8);
    for (wchar_t& c : plain) c = c >= L'A' && c <= L'Z' ? static_cast<wchar_t>(c - L'A' + L'a') : c;
    if (plain.starts_with(L"http://ok.test/") && plain.ends_with(L".mp3")) result.body = kMp3;
    else if (plain.ends_with(L".aac")) result.body = kAac;
    else if (plain.starts_with(L"http://404.test/")) result.status = 404;
    else if (plain.starts_with(L"http://html.test/")) result.body = "<html><body>This is a page, not a stream.</body></html>";
    else if (plain == L"http://pls.test/list.pls") result.body = "[playlist]\r\nNumberOfEntries=2\r\nFile1=http://pls.test/list.pls\r\nTitle1=loop\r\nFile2=http://ok.test/c.mp3\r\nTitle2=C\r\n";
    else if (plain == L"http://m3u.test/list.m3u") result.body = "http://ok.test/d.mp3\r\n";
    else if (plain == L"http://asx.test/list.asx") result.body = "<asx version=\"3.0\"><entry><ref href=\"http://ok.test/e.mp3\"/></entry></asx>";
    else if (plain == L"http://xspf.test/list.xspf") result.body = "<playlist version=\"1\" xmlns=\"http://xspf.org/ns/0/\"><trackList><track><location>http://ok.test/f.mp3</location></track></trackList></playlist>";
    else if (plain == L"http://trigger.test/x") {
        if (g_cancelOnTrigger) *g_cancelOnTrigger = true;
        result.body = kMp3;
    } else return HRESULT_FROM_WIN32(12029); // refused.test and anything else: connection refused
    return S_OK;
}

radio::Directory Servers() { return radio::Directory({L"ok1.fake"}); }

void TestDirectory() {
    Forget();
    radio::Directory directory({L"busy.fake", L"down.fake", L"ok1.fake"});
    std::vector<media::Station> stations;
    Check(directory.Get(L"/json/stations/search?tag=rock", 100, stations) == S_OK && directory.Server() == L"ok1.fake" && stations.size() == 8,
          "Directory: skips the servers that are busy or down and keeps the one that answers");
    Check(Requests(L"busy.fake") == 1 && Requests(L"down.fake") == 1 && Requests(L"ok1.fake") == 1, "Directory: one request per server tried");
    Forget();
    Check(directory.Get(L"/json/stations/search?tag=rock", 3, stations) == S_OK && stations.size() == 3 && Requests(L"busy.fake") == 0 && Requests(L"ok1.fake") == 1,
          "Directory: the server that answered last is asked first; the limit is respected");

    radio::Directory dead({L"busy.fake", L"down.fake"});
    Check(FAILED(dead.Get(L"/json/stations/search?tag=rock", 100, stations)), "Directory: every server failing is an error");
    Check(stations.empty() && dead.Server().empty(), "Directory: no station, no server after a failure");

    radio::Directory preferred({L"ok1.fake"}, L"busy.fake");
    Forget();
    Check(preferred.Get(L"/json/stations/search?tag=rock", 100, stations) == S_OK && preferred.Server() == L"ok1.fake" && Requests(L"busy.fake") == 1,
          "Directory: a preferred server that fails is dropped, the others are tried");
    Forget();
    Check(preferred.Get(L"/json/stations/search?tag=rock", 100, stations) == S_OK && Requests(L"busy.fake") == 0, "Directory: and not insisted upon");

    radio::Directory broken({L"ok1.fake"});
    Check(broken.Get(L"/json/stations/search?tag=broken", 100, stations) == HRESULT_FROM_WIN32(ERROR_INVALID_DATA), "Directory: an answer that is not JSON");
    Check(broken.Get(L"/json/stations/search?tag=missing", 100, stations) == MAKE_HRESULT(SEVERITY_ERROR, FACILITY_HTTP, 404), "Directory: an HTTP error status");

    std::atomic<bool> cancel{true};
    radio::Directory stopped({L"ok1.fake"}, L"ok1.fake");
    Forget();
    Check(stopped.Get(L"/json/stations/search?tag=rock", 100, stations, &cancel) == HRESULT_FROM_WIN32(ERROR_CANCELLED) && Requests(L"fake") == 0,
          "Directory: cancelled before the first request");
}

void TestKeys() {
    const auto key = [](const wchar_t* name, const wchar_t* url = L"http://x.test/a") { return radio::StationKey({.name = name, .url = url}); };
    Check(key(L"Radio  France-Inter") == key(L"radio france inter") && key(L"NRJ HD") == key(L"nrj") && key(L"Caf\u00E9") == key(L"Cafe\u0301"),
          "StationKey: case, spacing, punctuation, HD and composition of accents do not matter");
    Check(key(L"A") != key(L"B") && key(L"", L"http://x.test/a") != key(L"", L"http://x.test/b") && key(L"", L"http://x.test/a") == key(L"", L"https://X.test/a"),
          "StationKey: a nameless station is its link");
}

void TestStreamsAnnouncedByPlaylists() {
    Forget();
    std::atomic<bool> cancel{false};
    for (const wchar_t* link : {L"http://pls.test/list.pls", L"http://m3u.test/list.m3u", L"http://asx.test/list.asx", L"http://xspf.test/list.xspf", L"http://ok.test/a.mp3",
                                L"http://ok.test/b.aac"})
        Check(iptv::ProbeChannel(link, cancel) == iptv::Verdict::Stream, "A stream, or a playlist that announces one, answers");
    for (const wchar_t* link : {L"http://404.test/a.mp3", L"http://html.test/page", L"http://refused.test/x"})
        Check(iptv::ProbeChannel(link, cancel) == iptv::Verdict::Dead, "A missing link, a web page and a refused connection are dead");
    Check(Requests(L"pls.test/list.pls") == 1, "A playlist that lists itself is not read twice");
}

void TestSearch() {
    iptv::UpdateProgress progress;
    radio::Directory directory = Servers();
    size_t changes = 0;
    std::mutex changeMutex;
    const radio::Result result = radio::Search(media::StationsPath(L"tag", L"rock", L"", 200), 200, directory, progress, [&] {
        std::lock_guard lock(changeMutex);
        ++changes;
    });
    Check(SUCCEEDED(result.error) && !result.cancelled && result.server == L"ok1.fake", "Search: the directory answers");
    Expect(result.stations.size() == 4 && Names(result.stations) == L"Rock One | Rock Four | Rock Seven | Rock One", "Search: the stations that answer, in order",
           Names(result.stations));
    Check(result.stations.size() == 4 && result.stations[3].country == L"CA", "Search: the same name in another country is another station");
    Check(result.tested == 8 && result.dead == 3 && result.duplicates == 1, "Search: 8 tested (a station the directory marks broken is not), 3 dead, 1 duplicate");
    Check(progress.total == 8 && progress.done == 8 && changes >= 8, "Search: the progress counts every link");

    iptv::UpdateProgress worldProgress;
    const radio::Result world = radio::Search(media::StationsPath(L"tag", L"world", L"", 200), 200, directory, worldProgress);
    Expect(world.stations.size() == 3 && world.duplicates == 1 && world.stations[0].name == L"\u0420\u0430\u0434\u0438\u043E \u0420\u0435\u043A\u043E\u0440\u0434" &&
               world.stations[1].name == L"\u30E9\u30B8\u30AA\u65E5\u672C" && world.stations[2].name == L"Caf\u00E9 del Mar",
           "Search: Cyrillic, Japanese and accented names, the same name composed or not is one station", Names(world.stations));

    radio::Directory down({L"down.fake"});
    iptv::UpdateProgress downProgress;
    const radio::Result offline = radio::Search(media::StationsPath(L"tag", L"rock", L"", 200), 200, down, downProgress);
    Check(FAILED(offline.error) && offline.stations.empty() && !offline.cancelled, "Search: a directory that cannot be reached is an error, not an empty list");

    iptv::UpdateProgress before;
    before.cancel = true;
    radio::Directory fresh = Servers();
    const radio::Result stoppedEarly = radio::Search(media::StationsPath(L"tag", L"rock", L"", 200), 200, fresh, before);
    Check(stoppedEarly.cancelled && stoppedEarly.stations.empty(), "Search: cancelled before it starts");

    iptv::UpdateProgress during;
    g_cancelOnTrigger = &during.cancel;
    radio::Directory again = Servers();
    const radio::Result stopped = radio::Search(media::StationsPath(L"tag", L"trigger", L"", 200), 200, again, during);
    g_cancelOnTrigger = nullptr;
    Check(stopped.cancelled && stopped.stations.empty(), "Search: cancelled while the streams are tested, nothing is returned");
}

void TestRefresh() {
    const auto favorite = [](const wchar_t* name, const wchar_t* url, const wchar_t* uuid = L"") {
        media::Station station;
        station.name = name;
        station.url = url;
        station.uuid = uuid;
        return station;
    };
    const std::vector<media::Station> saved = {
        favorite(L"Alive FM", L"http://ok.test/a.mp3", L"u-alive"),
        favorite(L"Moved FM", L"http://404.test/old", L"move-1"),
        favorite(L"Named FM", L"http://404.test/n"),
        favorite(L"Gone FM", L"http://404.test/gone", L"same-1"),
        favorite(L"Alive FM again", L"https://OK.test/a.mp3"),
        favorite(L"Loose FM", L"http://404.test/l"),
        favorite(L"Nothing FM", L"http://404.test/nothing"),
        favorite(L"Stream by rtsp", L"rtsp://live.test/radio"),
    };
    Forget();
    iptv::UpdateProgress progress;
    radio::Directory directory = Servers();
    const radio::Result result = radio::Refresh(saved, directory, progress);
    Check(SUCCEEDED(result.error) && !result.cancelled, "Refresh: no error");
    Expect(result.stations.size() == 7 && Names(result.stations) == L"Alive FM | Moved FM | Named FM | Gone FM | Loose FM | Nothing FM | Stream by rtsp",
           "Refresh: every saved station once, in order (the duplicate is gone)", Names(result.stations));
    if (result.stations.size() == 7) {
        Check(result.stations[0].url == L"http://ok.test/a.mp3" && result.stations[0].uuid == L"u-alive", "Refresh: a station that answers is left as it is");
        Check(result.stations[1].url == L"http://ok.test/move-1.mp3" && result.stations[1].uuid == L"move-1", "Refresh: the link of a moved station comes from its uuid");
        Check(result.stations[2].url == L"http://ok.test/named.mp3" && result.stations[2].uuid == L"u-named",
              "Refresh: a station without uuid is found by its name, and its uuid is learned (not the one called \"Named FM Extra\")");
        Check(result.stations[3].url == L"http://404.test/gone" && result.stations[3].uuid == L"same-1", "Refresh: a station with no working link is left as it was");
        Check(result.stations[4].url == L"http://ok.test/loose.mp3" && result.stations[4].uuid == L"u-loose",
              "Refresh: a station found only by a loose search must carry the same name");
    }
    Expect(result.lost.size() == 2 && Names(result.lost) == L"Gone FM | Nothing FM", "Refresh: the stations with no working link are listed, not removed", Names(result.lost));
    Check(result.replaced == 3 && result.duplicates == 1 && result.dead == 2, "Refresh: 3 replaced, 1 duplicate (the same link over https), 2 lost; a link that cannot be tested is not lost");
    Check(result.stations.size() == 7 && result.stations[6].url == L"rtsp://live.test/radio", "Refresh: an rtsp favorite is kept as it was");
    Check(result.tested == saved.size() + 3 && progress.total == saved.size() + 3 && progress.done == progress.total,
          "Refresh: every saved link and every other link is tested once");
    Check(Requests(L"byuuid") == 1 && Requests(L"name_exact=true") == 4, "Refresh: one request by uuid for all, then one search by name per station left");
    Check(Requests(L"http://ok.test/a.mp3") == 1, "Refresh: an answering link is tested once");

    // Many stations: the uuids go by batches of 40.
    std::vector<media::Station> many;
    for (int i = 0; i < 85; ++i) {
        media::Station station;
        station.name = L"Station " + std::to_wstring(i);
        station.url = L"http://404.test/" + std::to_wstring(i);
        station.uuid = L"move-" + std::to_wstring(i);
        many.push_back(std::move(station));
    }
    Forget();
    iptv::UpdateProgress bigProgress;
    const radio::Result big = radio::Refresh(many, directory, bigProgress);
    Check(big.stations.size() == 85 && big.lost.empty() && big.replaced == 85 && Requests(L"byuuid") == 3 && Requests(L"name_exact") == 0,
          "Refresh: 85 stations that moved, found in 3 requests");

    // The directory cannot be reached: nothing proves the stations are gone, the caller is told.
    radio::Directory down({L"down.fake"});
    iptv::UpdateProgress downProgress;
    const radio::Result offline = radio::Refresh({favorite(L"Alive FM", L"http://ok.test/a.mp3"), favorite(L"Moved FM", L"http://404.test/old", L"move-1")}, down, downProgress);
    Check(FAILED(offline.error) && offline.stations.size() == 2 && offline.lost.size() == 1 && offline.replaced == 0 && offline.lost[0].name == L"Moved FM",
          "Refresh: a directory that cannot be reached is reported; the dead station stays in the list and in `lost`");

    iptv::UpdateProgress cancelled;
    cancelled.cancel = true;
    Check(radio::Refresh(saved, directory, cancelled).cancelled, "Refresh: cancelled");
    iptv::UpdateProgress none;
    const radio::Result empty = radio::Refresh({}, directory, none);
    Check(empty.stations.empty() && empty.lost.empty() && SUCCEEDED(empty.error) && !empty.cancelled, "Refresh: nothing saved, nothing to do");
}

} // namespace

int wmain() {
    net::SetTransport(Transport);
    TestDirectory();
    TestKeys();
    TestStreamsAnnouncedByPlaylists();
    TestSearch();
    TestRefresh();
    net::SetTransport(nullptr);
    if (g_failures) {
        std::fprintf(stderr, "%d check(s) failed\n", g_failures);
        return 1;
    }
    std::puts("[OK Radio] directory, tested streams, playlists, duplicates, moved and lost stations verified");
    return 0;
}
