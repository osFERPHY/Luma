#include "tools/tools.h"
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Media.Control.h>
#include <algorithm>
#include <string>

// Use Windows' currently selected media session. The browser may expose several
// tabs; the Windows API does not prove which website owns the selected session.
// This runs on a worker thread because WinRT async .get() must not block the UI.
std::string Tools::ControlMediaSession(const ToolCall& call, const std::atomic<bool>& cancelled)
{
    auto it = call.args.find("action");
    const std::string action = it == call.args.end() ? "" : it->second;
    if (action != "play" && action != "pause" && action != "next" && action != "previous")
        return "Error: unknown media session action.";
    if (cancelled) return "Error: media action cancelled.";
    try {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
        struct ApartmentGuard { ~ApartmentGuard() { winrt::uninit_apartment(); } } guard;
        using namespace winrt::Windows::Media::Control;
        auto manager = GlobalSystemMediaTransportControlsSessionManager::RequestAsync().get();
        if (cancelled) return "Error: media action cancelled.";
        auto session = manager.GetCurrentSession();
        if (!session) return "Error: no current Windows media session. Start a track in SoundCloud or another player first.";
        std::string source = winrt::to_string(session.SourceAppUserModelId());
        if (source.empty()) source = "unknown player";
        if (source.size() > 160) source.resize(160);
        auto info = session.GetPlaybackInfo();
        if (info) {
            const auto status = info.PlaybackStatus();
            if (action == "play" && status == GlobalSystemMediaTransportControlsSessionPlaybackStatus::Playing)
                return "OK: Windows reports playback is already playing. Player: " + source;
            if (action == "pause" && (status == GlobalSystemMediaTransportControlsSessionPlaybackStatus::Paused ||
                                      status == GlobalSystemMediaTransportControlsSessionPlaybackStatus::Stopped))
                return "OK: Windows reports playback is already paused or stopped. Player: " + source;
        }
        if (cancelled) return "Error: media action cancelled.";
        bool sent = false;
        if (action == "play") sent = session.TryPlayAsync().get();
        else if (action == "pause") sent = session.TryPauseAsync().get();
        else if (action == "next") sent = session.TrySkipNextAsync().get();
        else if (action == "previous") sent = session.TrySkipPreviousAsync().get();
        if (!sent) return "Error: the current player did not accept this media command. Player: " + source;
        return "OK: " + action + " command accepted by the Windows media session. Player: " + source + ". Playback was not verified.";
    } catch (const winrt::hresult_error&) {
        return "Error: Windows media session is unavailable.";
    } catch (...) {
        return "Error: Windows media session could not be controlled.";
    }
}
