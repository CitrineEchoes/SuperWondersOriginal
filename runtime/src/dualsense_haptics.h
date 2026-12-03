// A DualSense's voice coils for the game's HD rumble (and controller speaker), played by RenHDrum (renhdrum.dll /
// librenhdrum.so beside the game: MIT OR Apache-2.0, loaded at run time). Over USB the controller's four-channel sound
// card carries them; over Bluetooth, HID output reports (0x36 with speaker/triggers or 0x32 haptics-only) are built by
// RenHDrum and written every ~10.67 ms via SDL HIDAPI. Without the library or DualSense, plain SDL rumble stays active.
// NX_DUALSENSE_HAPTICS=0 turns it off.
#pragma once
#include <cstddef>
#include <cstdint>

namespace nx::dualsense {

// The game's HD rumble for the DualSense with this SDL joystick id: {amplitude low, frequency low, amplitude high,
// frequency high} of its left and right actuator, as the game sent them (no strength applied). `strength` is the
// player's rumble setting, percent. Any thread; cheap, the controller is opened on the module's own thread.
void play(uint32_t sdl_id, const float left[4], const float right[4], int strength, bool bluetooth = false,
          const char* hid_path = nullptr, const char* serial = nullptr, uint16_t product_id = 0x0CE6);

// True while the voice coils of that controller are played by us: its plain SDL rumble must stay off then.
bool owns(uint32_t sdl_id);

// Update HD rumble strength immediately (0..100%) without waiting for the next vibration packet.
void set_strength(int strength);

// Track DualSense attach/detach (USB or Bluetooth) so the haptics/speaker stream is ready for voices and rumble.
void notify_connected(uint32_t sdl_id, bool bluetooth = false, const char* hid_path = nullptr,
                      const char* serial = nullptr, uint16_t product_id = 0x0CE6);
inline void notify_wired(uint32_t sdl_id) { notify_connected(sdl_id); }
void notify_disconnected(uint32_t sdl_id);

// True while a DualSense audio/HID session is open with RenHDrum speaker mixing active.
bool speaker_active();

// Update DualSense speaker routing (Talking Flower voices) and overall speaker volume (0..100%).
void configure_speaker(bool talk_flower_enabled, int speaker_volume_percent);

// Push mono/stereo PCM ([-1, 1]) for a tagged voice (e.g. Talking Flower) to the DualSense speaker.
void push_game_audio(uint32_t voice_id, const float* mono_or_stereo, size_t frames, int channels, int rate);

}  // namespace nx::dualsense
