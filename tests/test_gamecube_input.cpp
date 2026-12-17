// SPDX-License-Identifier: MIT
// GameCube adapter over recomp-input-core: the existing controllers.cfg text
// round-trips unchanged, pad conversion keeps its thresholds, and the core
// resolves physical identities for two same-model pads.
#include "../native/gx/gamecube_input.hpp"
#include <cstdio>
#include <cstdlib>
#include <sstream>
#define CHECK(value) do{if(!(value)){std::fprintf(stderr,"gamecube input check failed: %d\n",__LINE__);std::abort();}}while(0)
namespace input=gcnllr::gamecube_input;

static ri_device pad(uint32_t id,const char* guid,const char* physical) {
    ri_device device{};device.id=id;
    input::copy_text(device.guid,sizeof device.guid,guid);
    input::copy_text(device.physical_key,sizeof device.physical_key,physical);
    input::copy_text(device.name,sizeof device.name,"Pad");
    return device;
}

int main() {
    // Version 1 file written by the previous serializer: keyboard on port 1,
    // a pad selected by path on port 2, a model-only pad on port 3.
    std::ostringstream expected;
    expected<<"1\n\"keyboard\" \"\"\n";
    for(const auto key:input::keyboard_defaults)expected<<"1 "<<key<<' ';
    expected<<"\n";
    // Default pad map in the previous Kind encoding (4 = axis -, 3 = axis +).
    std::ostringstream gamepad;
    gamepad<<"4 0 3 0 4 1 3 1 4 2 3 2 4 3 3 3 3 4 3 5 3 4 3 5 2 0 2 1 2 2 2 3 2 10 2 6 2 13 2 14 2 11 2 12 ";
    expected<<gamepad.str()<<"\n";
    expected<<"\"0300aaaa:path:\\\\\\\\?\\\\HID#1\" \"Left Pad\"\n";
    for(const auto key:input::keyboard_defaults)expected<<"1 "<<key<<' ';
    expected<<"\n"<<gamepad.str()<<"\n";
    expected<<"\"0300aaaa\" \"\"\n0 0 ";
    for(size_t i=1;i<input::ControlCount;++i)expected<<"0 0 ";
    expected<<"\n"<<gamepad.str()<<"\n";
    expected<<"\"\" \"\"\n";
    for(const auto key:input::keyboard_defaults)expected<<"1 "<<key<<' ';
    expected<<"\n"<<gamepad.str()<<"\n";
    const auto path=std::filesystem::temp_directory_path()/"gcn-input-contract.cfg";
    {std::ofstream(path)<<expected.str();}
    input::Profile profile;
    CHECK(input::load(path,profile));
    std::filesystem::remove(path);
    std::ostringstream written;input::serialize(written,profile);
    CHECK(written.str()==expected.str());
    CHECK(profile[0].sources==RI_SOURCE_KEYBOARD && profile[1].sources==RI_SOURCE_GAMEPAD &&
          profile[2].sources==RI_SOURCE_GAMEPAD && profile[3].sources==RI_SOURCE_NONE);
    CHECK(!std::strcmp(profile[1].physical_key,"path:\\\\?\\HID#1") && !profile[2].physical_key[0]);
    CHECK(profile[0].pad_binding[input::MainLeft]==RI_AXIS(SDL_GAMEPAD_AXIS_LEFTX,0));
    CHECK(profile[0].pad_binding[input::A]==RI_BUTTON(SDL_GAMEPAD_BUTTON_SOUTH));
    {   // Invalid records leave the destination unchanged.
        std::ofstream(path)<<"1\n\"keyboard\" \"\"\n2 3\n";
        input::Profile kept=profile;CHECK(!input::load(path,kept));
        CHECK(!std::memcmp(&kept,&profile,sizeof kept));std::filesystem::remove(path);
    }

    // Long OS paths reduce to the same digest for saved and live identities.
    const std::string long_path(200,'x');
    const auto digest=input::physical_identity("path:"+long_path);
    CHECK(digest.rfind("fnv:",0)==0 && digest==input::physical_identity("path:"+long_path));
    input::Port long_port=input::unassigned_port();
    CHECK(input::set_device_key(long_port,"0300bbbb:path:"+long_path) && digest==long_port.physical_key);

    // Two identical models: the saved physical key selects the right one,
    // and the model-only seat takes the remaining unclaimed pad.
    ri_context* context=ri_create(4,input::ControlCount,nullptr,nullptr);
    CHECK(context && ri_restore(context,profile.data(),profile.size()));
    ri_device devices[]={pad(7,"0300aaaa","path:\\\\?\\HID#0"),pad(9,"0300aaaa","path:\\\\?\\HID#1")};
    devices[1].axes[SDL_GAMEPAD_AXIS_LEFTX]=20000;
    devices[1].axes[SDL_GAMEPAD_AXIS_LEFTY]=-4000;
    devices[1].axes[SDL_GAMEPAD_AXIS_LEFT_TRIGGER]=30000;
    devices[1].axes[SDL_GAMEPAD_AXIS_RIGHT_TRIGGER]=20000;
    devices[1].buttons=1u<<SDL_GAMEPAD_BUTTON_SOUTH;
    std::array<uint8_t,SDL_SCANCODE_COUNT> keys{};
    keys[SDL_SCANCODE_RIGHT]=keys[SDL_SCANCODE_X]=keys[SDL_SCANCODE_S]=1;
    ri_update(context,devices,2,keys.data(),keys.size());
    uint32_t id=0;
    CHECK(ri_player_device_id(context,1,&id) && id==9);
    CHECK(ri_player_device_id(context,2,&id) && id==7);
    CHECK(ri_connected(context,0) && !ri_connected(context,3));
    ri_player player;
    ri_get_player(context,0,&player);
    const auto keyboard=input::sample(player,ri_sample(context,0),keys.data(),nullptr);
    CHECK(keyboard.stick_x==255 && keyboard.stick_y==128 && (keyboard.buttons&0x100) &&
          (keyboard.buttons&0x40) && keyboard.trigger_l==255);
    ri_get_player(context,1,&player);
    const auto analog=input::sample(player,ri_sample(context,1),keys.data(),&devices[1]);
    CHECK(analog.stick_x==128+20000/256 && analog.stick_y==128 && analog.substick_x==128);
    CHECK((analog.buttons&0x100) && (analog.buttons&0x40) && !(analog.buttons&0x20));
    CHECK(analog.trigger_l==30000/128 && analog.trigger_r==20000/128);
    // A disconnected selected pad does not inherit the other identical model.
    ri_update(context,devices,1,keys.data(),keys.size());
    CHECK(!ri_player_device_id(context,1,&id) && ri_player_device_id(context,2,&id) && id==7);
    ri_destroy(context);
    std::puts("gamecube input: v1 profile round trip, pad thresholds and physical identity PASS");
}
