// SPDX-License-Identifier: MIT
#pragma once
#include <SDL3/SDL.h>
#include <algorithm>
#include <cstdlib>
#include <string>
#include <string_view>
#include <vector>

namespace gcnllr::outputs {
struct Device {
    std::string key;
    std::string label;
    Uint32 id;
};

// SDL instance IDs belong to one process. Save the name and its occurrence
// instead, so identical headsets remain separate choices across launches.
inline std::vector<Device> devices(bool audio) {
    std::vector<Device> list{{"default",audio ? "System default" : "Automatic",0}};
    if(audio) list.push_back({"none","None",0});
    const auto subsystem = audio ? SDL_INIT_AUDIO : SDL_INIT_VIDEO;
    if (!SDL_WasInit(subsystem) && !SDL_InitSubSystem(subsystem)) return list;
    int n=0;
    auto ids=audio ? SDL_GetAudioPlaybackDevices(&n) : SDL_GetDisplays(&n);
    for(int i=0;ids && i<n;i++) {
        const char* name=audio ? SDL_GetAudioDeviceName(ids[i]) : SDL_GetDisplayName(ids[i]);
        if(!name || !*name)continue;
        Uint64 hash=14695981039346656037ull;
        for(auto p=name;*p;p++) hash=(hash ^ static_cast<unsigned char>(*p))*1099511628211ull;
        const auto prefix=std::to_string(hash)+"-";
        unsigned index=1;
        for(const auto& item:list) if(!item.key.compare(0,prefix.size(),prefix))++index;
        list.push_back({prefix+std::to_string(index),std::string(name)+
            (index>1?" ("+std::to_string(index)+")":""),ids[i]});
    }
    SDL_free(ids);
    return list;
}

inline Uint32 selected(bool audio) {
    const char* key=std::getenv(audio?"GCNLLR_AUDIO_OUTPUT":"GCNLLR_DISPLAY_OUTPUT");
    if(key && *key && std::string_view(key)!="default")
        for(const auto& item:devices(audio)) if(item.key==key)return item.id;
    return 0;
}

inline SDL_AudioDeviceID playback() {
    const auto device=selected(true);
    return device ? device : SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK;
}

inline void place(SDL_Window* window) {
    const char* pair=std::getenv("GCNLLR_LOCAL_PAIR");
    if(!pair)return;
    SDL_DisplayID display=selected(false);
    if(!display)display=SDL_GetPrimaryDisplay();
    SDL_Rect work{};
    if(!SDL_GetDisplayUsableBounds(display,&work))return;
    int width=0,height=0;
    SDL_GetWindowSize(window,&width,&height);
    const int offset=std::max(0,work.w-width-24);
    SDL_SetWindowPosition(window,work.x+12+(*pair=='2'?offset:0),
                          work.y+std::max(48,(work.h-height)/2));
}
}
