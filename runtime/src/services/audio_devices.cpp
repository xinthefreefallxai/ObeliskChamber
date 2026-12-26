// SPDX-License-Identifier: GPL-3.0-or-later
// Lists the active render endpoints for [audio] device and for the start-up log of the host sink. Windows: IMMDeviceEnumerator (the XAudio2
// sink). Linux: SDL3's playback devices (the SDL sink); the id of a device is its name, the one thing SDL keeps the same between runs.
// Without SDL3 in the build (NXRT_HAVE_SDL_AUDIO off) the Linux list is empty.
#ifdef _WIN32
#include <windows.h>
#include <objbase.h>
#include <mmdeviceapi.h>
#include <functiondiscoverykeys_devpkey.h>

#include <string>
#include <vector>

#include "nxrt/audio_sink.h"

#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "uuid.lib")       // PKEY_Device_FriendlyName

namespace nxrt::audio {
namespace {

std::string wide_to_utf8(const wchar_t* w) {
    if (!w || !*w) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) return {};
    std::string out(static_cast<size_t>(n - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, -1, out.data(), n, nullptr, nullptr);
    return out;
}

}  // namespace

std::wstring default_output_id() {
    std::wstring out;
    const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (com != S_OK && com != S_FALSE && com != RPC_E_CHANGED_MODE) return out;
    IMMDeviceEnumerator* en = nullptr;
    if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator),
                                   reinterpret_cast<void**>(&en))) &&
        en) {
        IMMDevice* def = nullptr;
        if (SUCCEEDED(en->GetDefaultAudioEndpoint(eRender, eConsole, &def)) && def) {
            LPWSTR id = nullptr;
            if (SUCCEEDED(def->GetId(&id)) && id) {
                out = id;
                CoTaskMemFree(id);
            }
            def->Release();
        }
        en->Release();
    }
    if (com == S_OK || com == S_FALSE) CoUninitialize();
    return out;
}

std::vector<OutputDevice> list_output_devices() {
    std::vector<OutputDevice> out;
    // Balanced with CoUninitialize below. An existing COM mode on this thread (RPC_E_CHANGED_MODE) is kept.
    const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (com != S_OK && com != S_FALSE && com != RPC_E_CHANGED_MODE) return out;
    const bool owns_com = com == S_OK || com == S_FALSE;

    IMMDeviceEnumerator* en = nullptr;
    if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator),
                                   reinterpret_cast<void**>(&en))) &&
        en) {
        std::wstring default_id;
        IMMDevice* def = nullptr;
        if (SUCCEEDED(en->GetDefaultAudioEndpoint(eRender, eConsole, &def)) && def) {
            LPWSTR id = nullptr;
            if (SUCCEEDED(def->GetId(&id)) && id) {
                default_id = id;
                CoTaskMemFree(id);
            }
            def->Release();
        }

        IMMDeviceCollection* coll = nullptr;
        if (SUCCEEDED(en->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &coll)) && coll) {
            UINT count = 0;
            coll->GetCount(&count);
            for (UINT i = 0; i < count; i++) {
                IMMDevice* dev = nullptr;
                if (FAILED(coll->Item(i, &dev)) || !dev) continue;

                OutputDevice d;
                LPWSTR id = nullptr;
                if (SUCCEEDED(dev->GetId(&id)) && id) {
                    d.id = id;
                    d.id_utf8 = wide_to_utf8(id);
                    CoTaskMemFree(id);
                }
                IPropertyStore* props = nullptr;
                if (SUCCEEDED(dev->OpenPropertyStore(STGM_READ, &props)) && props) {
                    PROPVARIANT pv;
                    PropVariantInit(&pv);
                    if (SUCCEEDED(props->GetValue(PKEY_Device_FriendlyName, &pv)) && pv.vt == VT_LPWSTR) {
                        d.name = wide_to_utf8(pv.pwszVal);
                    }
                    PropVariantClear(&pv);
                    props->Release();
                }
                d.is_default = !d.id.empty() && d.id == default_id;
                out.push_back(std::move(d));
                dev->Release();
            }
            coll->Release();
        }
        en->Release();
    }

    if (owns_com) CoUninitialize();
    return out;
}

}  // namespace nxrt::audio

#else   // Linux: SDL3

#include <string>
#include <vector>

#include "nxrt/audio_sink.h"

#if defined(NXRT_HAVE_SDL_AUDIO) && NXRT_HAVE_SDL_AUDIO
#include <SDL3/SDL.h>
#endif

namespace nxrt::audio {
namespace {

#if defined(NXRT_HAVE_SDL_AUDIO) && NXRT_HAVE_SDL_AUDIO
// UTF-8 to wchar_t (UTF-32 here); a malformed sequence becomes U+FFFD.
std::wstring utf8_to_wide(const std::string& u) {
    std::wstring out;
    for (size_t i = 0; i < u.size();) {
        const unsigned char c = static_cast<unsigned char>(u[i]);
        const size_t len = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : (c >> 3) == 30 ? 4 : 0;
        if (len == 0 || i + len > u.size()) {
            out.push_back(0xFFFD);
            i++;
            continue;
        }
        uint32_t cp = len == 1 ? c : c & (0xFFu >> (len + 1));
        bool bad = false;
        for (size_t k = 1; k < len; k++) {
            const unsigned char cc = static_cast<unsigned char>(u[i + k]);
            if ((cc & 0xC0) != 0x80) bad = true;
            cp = (cp << 6) | (cc & 0x3F);
        }
        out.push_back(bad ? 0xFFFD : static_cast<wchar_t>(cp));
        i += bad ? 1 : len;
    }
    return out;
}

struct Subsystem {   // keeps SDL's audio subsystem initialised while the list is read
    bool ok = SDL_InitSubSystem(SDL_INIT_AUDIO);
    ~Subsystem() {
        if (ok) SDL_QuitSubSystem(SDL_INIT_AUDIO);
    }
};
#endif

}  // namespace

std::wstring default_output_id() {
    for (const OutputDevice& d : list_output_devices())
        if (d.is_default) return d.id;
    return {};
}

std::vector<OutputDevice> list_output_devices() {
    std::vector<OutputDevice> out;
#if defined(NXRT_HAVE_SDL_AUDIO) && NXRT_HAVE_SDL_AUDIO
    Subsystem sub;
    if (!sub.ok) return out;
    const char* default_name = SDL_GetAudioDeviceName(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK);
    int n = 0;
    SDL_AudioDeviceID* ids = SDL_GetAudioPlaybackDevices(&n);
    if (!ids) return out;
    for (int i = 0; i < n; i++) {
        const char* name = SDL_GetAudioDeviceName(ids[i]);
        if (!name || !*name) continue;
        OutputDevice d;
        d.name = name;
        d.id = utf8_to_wide(d.name);
        d.is_default = default_name && d.name == default_name;
        out.push_back(std::move(d));
    }
    SDL_free(ids);
#endif
    return out;
}

}  // namespace nxrt::audio

#endif
