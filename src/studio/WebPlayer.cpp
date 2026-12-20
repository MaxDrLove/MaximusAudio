// WebPlayer.cpp - implementation of web::Player (WebPlayer.h): an Edge WebView2 control inside a studio window that
// shows the official YouTube, SoundCloud or Twitch player.
// The player page is generated in memory and served to the view by a WebResourceRequested handler at a fixed origin,
// so no network request is needed for it; navigation away from that origin is cancelled and the link goes to the
// default browser instead. Creation is asynchronous and happens in three steps: environment, controller, then
// Configure and Navigate. Everything runs on the UI thread (WebView2 is STA, callbacks arrive through its message
// loop). Callbacks hold only a weak_ptr to Impl, so a late callback after Close or destruction does nothing.
#include "WebPlayer.h"

#include "MediaLinks.h"
#include "StudioCore.h"

#include <shellapi.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <wrl.h>
#include <wrl/event.h>

#include "WebView2.h"
#include "WebView2EnvironmentOptions.h"

namespace maximus_studio::web {
namespace {

using Microsoft::WRL::Callback;
using Microsoft::WRL::ComPtr;
using Microsoft::WRL::Make;

// WebView2 hands out strings allocated with CoTaskMemAlloc: copy to a std::wstring and free in one place.
std::wstring TakeString(LPWSTR text) {
    std::wstring value = text ? text : L"";
    CoTaskMemFree(text);
    return value;
}

// Case-insensitive prefix test with an ordinal comparison (no locale rules), as URL schemes and hosts are case-blind.
bool StartsWith(std::wstring_view text, std::wstring_view prefix) {
    return text.size() >= prefix.size() && CompareStringOrdinal(text.data(), static_cast<int>(prefix.size()), prefix.data(),
                                                                static_cast<int>(prefix.size()), TRUE) == CSTR_EQUAL;
}

// Origin of the generated page: only content from here may talk to the application, and the view may not leave it.
std::wstring EmbedOrigin() { return std::wstring(L"https://") + online::kEmbedHost + L"/"; }

// Opens a link in the default browser, for web links only (media::IsWebLink), so that page content cannot make the
// application launch anything else.
void OpenInBrowser(HWND owner, const std::wstring& uri) {
    if (media::IsWebLink(uri))
        ShellExecuteW(GetAncestor(owner, GA_ROOT), L"open", uri.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

} // namespace

// Version of the installed WebView2 runtime; empty when it is not installed (the studio then offers the download).
std::wstring RuntimeVersion() {
    LPWSTR version = nullptr;
    if (FAILED(GetAvailableCoreWebView2BrowserVersionString(nullptr, &version))) return {};
    return TakeString(version);
}

// Per-user folder for the browsing data of WebView2 (cookies, cache). Empty if the known folder cannot be found, in
// which case WebView2 picks its own default location.
std::wstring DataFolder() {
    PWSTR local = nullptr;
    std::wstring folder;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_DEFAULT, nullptr, &local)))
        folder = std::wstring(local) + L"\\MaximusAudio\\WebView2";
    CoTaskMemFree(local);
    return folder;
}

// All the state of one player. It is shared_ptr owned so that callbacks can keep a weak reference.
// host: window whose client area the view fills. page: the generated HTML (UTF-8) served for the embed address.
// creating: environment or controller creation is still pending. showing: a page is wanted (set by Open, cleared by Stop,
// Close and failures); it keeps load errors and process crashes from being reported while nothing is meant to play.
struct Player::Impl : std::enable_shared_from_this<Impl> {
    HWND host = nullptr;
    std::string page;
    Events events;
    ComPtr<ICoreWebView2Environment> environment;
    ComPtr<ICoreWebView2Controller> controller;
    ComPtr<ICoreWebView2> view;
    bool creating = false, showing = false;

    // Makes the view fill the client area of the host.
    void Fit() {
        if (!controller || !host) return;
        RECT bounds{};
        GetClientRect(host, &bounds);
        controller->put_Bounds(bounds);
        controller->NotifyParentWindowPositionChanged(); // surface moved to the video window or full screen
    }
    // Shows the view and loads the generated page; a failure to start the navigation is reported like any other.
    void Navigate() {
        if (!view) return;
        controller->put_IsVisible(TRUE);
        Fit();
        const HRESULT hr = view->Navigate(online::kEmbedPage);
        if (FAILED(hr) && events.failed) events.failed(hr);
    }
    // Closes the controller (which destroys the browser window) and drops every reference. Clearing creating makes a
    // completion callback that is still pending ignore its result.
    void Release() {
        if (controller) controller->Close();
        view.Reset();
        controller.Reset();
        environment.Reset();
        creating = false;
    }
    // Common failure path: tear everything down, stop wanting a page and tell the owner.
    void Fail(HRESULT hr) {
        Release();
        showing = false;
        if (events.failed) events.failed(hr);
    }

    // Turns the view into a bare player (no dev tools, context menu, status bar, zoom or host objects) and installs the
    // event handlers. The handler tokens are not kept: the handlers live as long as the view does.
    void Configure() {
        ComPtr<ICoreWebView2Settings> settings;
        if (SUCCEEDED(view->get_Settings(&settings))) {
            settings->put_AreDevToolsEnabled(FALSE);
            settings->put_AreDefaultContextMenusEnabled(FALSE);
            settings->put_IsStatusBarEnabled(FALSE);
            settings->put_IsZoomControlEnabled(FALSE);
            settings->put_AreHostObjectsAllowed(FALSE);
        }
        // Opaque black behind the page while the player loads.
        ComPtr<ICoreWebView2Controller2> controller2;
        if (SUCCEEDED(controller.As(&controller2))) controller2->put_DefaultBackgroundColor({255, 0, 0, 0});

        // Each handler captures a weak_ptr: WebView2 can still call it after the Player was closed or destroyed.
        std::weak_ptr<Impl> weak = weak_from_this();
        EventRegistrationToken token{};
        // A failed load is reported as a connection error, except a navigation that was canceled on purpose.
        view->add_NavigationCompleted(
            Callback<ICoreWebView2NavigationCompletedEventHandler>(
                [weak](ICoreWebView2*, ICoreWebView2NavigationCompletedEventArgs* args) -> HRESULT {
                    auto self = weak.lock();
                    BOOL ok = TRUE;
                    COREWEBVIEW2_WEB_ERROR_STATUS error{};
                    if (self && self->showing && SUCCEEDED(args->get_IsSuccess(&ok)) && !ok &&
                        SUCCEEDED(args->get_WebErrorStatus(&error)) && error != COREWEBVIEW2_WEB_ERROR_STATUS_OPERATION_CANCELED &&
                        self->events.failed) self->events.failed(HRESULT_FROM_WIN32(ERROR_CONNECTION_ABORTED));
                    return S_OK;
                }).Get(), &token);
        // The generated page is served from memory for the embed address (no-store: it is never cached); any other
        // address of that origin gets a 404.
        view->AddWebResourceRequestedFilter((EmbedOrigin() + L"*").c_str(), COREWEBVIEW2_WEB_RESOURCE_CONTEXT_ALL);
        view->add_WebResourceRequested(
            Callback<ICoreWebView2WebResourceRequestedEventHandler>(
                [weak](ICoreWebView2*, ICoreWebView2WebResourceRequestedEventArgs* args) -> HRESULT {
                    auto self = weak.lock();
                    ComPtr<ICoreWebView2WebResourceRequest> request;
                    LPWSTR raw = nullptr;
                    if (!self || !self->environment || FAILED(args->get_Request(&request)) || FAILED(request->get_Uri(&raw)))
                        return S_OK;
                    const std::wstring uri = TakeString(raw);
                    const bool known = CompareStringOrdinal(uri.c_str(), -1, online::kEmbedPage, -1, TRUE) == CSTR_EQUAL;
                    const std::string& body = known ? self->page : std::string();
                    ComPtr<IStream> stream;
                    stream.Attach(SHCreateMemStream(reinterpret_cast<const BYTE*>(body.data()), static_cast<UINT>(body.size())));
                    ComPtr<ICoreWebView2WebResourceResponse> response;
                    if (SUCCEEDED(self->environment->CreateWebResourceResponse(
                            stream.Get(), known ? 200 : 404, known ? L"OK" : L"Not Found",
                            L"Content-Type: text/html; charset=utf-8\r\nCache-Control: no-store", &response)))
                        args->put_Response(response.Get());
                    return S_OK;
                })
                .Get(),
            &token);
        // State messages from the page script (ready, playing, ended...) are parsed and forwarded, but only when the
        // document that sent them comes from the embed origin.
        view->add_WebMessageReceived(
            Callback<ICoreWebView2WebMessageReceivedEventHandler>(
                [weak](ICoreWebView2*, ICoreWebView2WebMessageReceivedEventArgs* args) -> HRESULT {
                    auto self = weak.lock();
                    LPWSTR source = nullptr, message = nullptr;
                    if (!self || FAILED(args->get_Source(&source))) return S_OK;
                    const bool ours = StartsWith(TakeString(source), EmbedOrigin());
                    if (!ours || FAILED(args->TryGetWebMessageAsString(&message))) return S_OK;
                    online::WebState state;
                    if (online::ParseWebState(TakeString(message), state) && self->events.state) self->events.state(state);
                    return S_OK;
                })
                .Get(),
            &token);
        // The view never leaves the embed origin (a blank page is allowed): other addresses are canceled and opened in
        // the browser. Pop-up windows are not created either; their target goes to the browser as well.
        view->add_NavigationStarting(
            Callback<ICoreWebView2NavigationStartingEventHandler>(
                [weak](ICoreWebView2*, ICoreWebView2NavigationStartingEventArgs* args) -> HRESULT {
                    auto self = weak.lock();
                    LPWSTR raw = nullptr;
                    if (!self || FAILED(args->get_Uri(&raw))) return S_OK;
                    const std::wstring uri = TakeString(raw);
                    if (StartsWith(uri, EmbedOrigin()) || uri == L"about:blank") return S_OK;
                    args->put_Cancel(TRUE);
                    OpenInBrowser(self->host, uri);
                    return S_OK;
                })
                .Get(),
            &token);
        view->add_NewWindowRequested(
            Callback<ICoreWebView2NewWindowRequestedEventHandler>(
                [weak](ICoreWebView2*, ICoreWebView2NewWindowRequestedEventArgs* args) -> HRESULT {
                    auto self = weak.lock();
                    args->put_Handled(TRUE);
                    LPWSTR raw = nullptr;
                    if (self && SUCCEEDED(args->get_Uri(&raw))) OpenInBrowser(self->host, TakeString(raw));
                    return S_OK;
                })
                .Get(),
            &token);
        // The embedded player entered or left HTML full screen; the owner decides how to show it.
        view->add_ContainsFullScreenElementChanged(
            Callback<ICoreWebView2ContainsFullScreenElementChangedEventHandler>([weak](ICoreWebView2* sender, IUnknown*) -> HRESULT {
                auto self = weak.lock();
                BOOL full = FALSE;
                if (self && SUCCEEDED(sender->get_ContainsFullScreenElement(&full)) && self->events.fullScreen)
                    self->events.fullScreen(full != FALSE);
                return S_OK;
            }).Get(),
            &token);
        // The browser process exiting is fatal for this player; a crashed renderer is recovered by reloading the page,
        // but only while a page is actually wanted.
        view->add_ProcessFailed(
            Callback<ICoreWebView2ProcessFailedEventHandler>(
                [weak](ICoreWebView2* sender, ICoreWebView2ProcessFailedEventArgs* args) -> HRESULT {
                    auto self = weak.lock();
                    COREWEBVIEW2_PROCESS_FAILED_KIND kind{};
                    if (!self || FAILED(args->get_ProcessFailedKind(&kind))) return S_OK;
                    if (kind == COREWEBVIEW2_PROCESS_FAILED_KIND_BROWSER_PROCESS_EXITED) self->Fail(E_ABORT);
                    else if (kind == COREWEBVIEW2_PROCESS_FAILED_KIND_RENDER_PROCESS_EXITED && self->showing) sender->Reload();
                    return S_OK;
                })
                .Get(),
            &token);
    }

    // Step 2 of the creation (the environment exists): creates the controller inside the host window. The completion
    // handler configures the view and navigates at once if a page is wanted, otherwise it keeps the view hidden.
    HRESULT CreateController() {
        std::weak_ptr<Impl> weak = weak_from_this();
        return environment->CreateCoreWebView2Controller(
            host, Callback<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
                      [weak](HRESULT result, ICoreWebView2Controller* created) -> HRESULT {
                          auto self = weak.lock();
                          if (!self || !self->creating) return S_OK;
                          if (FAILED(result) || !created) {
                              self->Fail(FAILED(result) ? result : E_FAIL);
                              return S_OK;
                          }
                          self->creating = false;
                          self->controller = created;
                          if (FAILED(created->get_CoreWebView2(&self->view))) {
                              self->Fail(E_FAIL);
                              return S_OK;
                          }
                          self->Configure();
                          if (self->showing) self->Navigate();
                          else created->put_IsVisible(FALSE);
                          return S_OK;
                      })
                      .Get());
    }

    // Step 1 of the creation: fails with ERROR_FILE_NOT_FOUND when the WebView2 runtime is not installed, otherwise
    // creates the environment asynchronously (the completion handler then calls CreateController).
    HRESULT Create() {
        if (RuntimeVersion().empty()) return HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND);
        auto options = Make<CoreWebView2EnvironmentOptions>();
        // The user chose playback in the studio: sound starts without an extra click in the page.
        options->put_AdditionalBrowserArguments(L"--autoplay-policy=no-user-gesture-required");
        options->put_Language(UiLocaleName().c_str());
        const std::wstring folder = DataFolder();
        std::weak_ptr<Impl> weak = weak_from_this();
        creating = true;
        const HRESULT hr = CreateCoreWebView2EnvironmentWithOptions(
            nullptr, folder.empty() ? nullptr : folder.c_str(), options.Get(),
            Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
                [weak](HRESULT result, ICoreWebView2Environment* created) -> HRESULT {
                    auto self = weak.lock();
                    if (!self || !self->creating) return S_OK;
                    if (FAILED(result) || !created) {
                        self->Fail(FAILED(result) ? result : E_FAIL);
                        return S_OK;
                    }
                    self->environment = created;
                    if (const HRESULT next = self->CreateController(); FAILED(next)) self->Fail(next);
                    return S_OK;
                })
                .Get());
        if (FAILED(hr)) creating = false;
        return hr;
    }
};

Player::Player() : impl_(std::make_shared<Impl>()) {}
Player::~Player() { Close(); }

// Plays a link in host. The page and the event handlers are stored first: if the view does not exist yet it is created
// and the stored page is loaded when it is ready (an Open during creation just replaces the page); if it exists, it
// is moved to the host if needed and navigated now.
HRESULT Player::Open(HWND host, const online::ServiceLink& link, int volume, Events events) {
    Impl& s = *impl_;
    s.page = online::EmbedPage(link, volume);
    s.events = std::move(events);
    s.showing = true;
    if (s.controller) {
        if (s.host != host) SetHost(host);
        s.Navigate();
        return S_OK;
    }
    s.host = host;
    if (s.creating) return S_OK; // the page will open when creation finishes
    const HRESULT hr = s.Create();
    if (FAILED(hr)) s.showing = false;
    return hr;
}

// Sends a command to the page script as JSON; ignored when no page is shown.
void Player::Command(std::wstring_view command, double value) {
    if (impl_->view && impl_->showing) impl_->view->PostWebMessageAsJson(online::WebCommand(command, value).c_str());
}

void Player::Fit() { impl_->Fit(); }

void Player::SetHost(HWND host) {
    Impl& s = *impl_;
    s.host = host;
    if (s.controller) {
        s.controller->put_ParentWindow(host);
        s.Fit();
    }
}

// Loading a blank page unloads the player page, which silences it; the view stays created for the next Open.
void Player::Stop() {
    Impl& s = *impl_;
    s.showing = false;
    if (!s.view) return;
    s.view->Navigate(L"about:blank");
    s.controller->put_IsVisible(FALSE);
}

// Also runs from the destructor: showing is cleared first so that no late event reaches the owner.
void Player::Close() {
    impl_->showing = false;
    impl_->Release();
}

bool Player::Ready() const { return impl_->view != nullptr; }

} // namespace maximus_studio::web
