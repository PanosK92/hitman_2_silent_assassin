#pragma once

// Mixes the game's DirectSound buffers (dsound.cpp) to the audio device. A muted run still plays every buffer in real
// time, because the game streams its music and speech by watching play positions.
void audio_start(bool mute);
void audio_stop();
