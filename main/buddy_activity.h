#pragma once
// Smart Edition V3.4: shared, bounded audio telemetry. No new audio queues.
#include <atomic>
#include <cstdint>
#include <cstddef>
#include <cstring>
#include <esp_timer.h>

namespace BuddyActivity {
inline std::atomic<int> timeout_seconds{0}; // mobile module loads stored default
inline std::atomic<int> threshold{60};
inline std::atomic<int> mic_level{0}, speaker_level{0};
inline std::atomic<uint32_t> last_sound{0}, last_mic{0}, last_output{0};
inline std::atomic<int> emotion{0}; // 0 neutral, 1 happy, 2 sad, 3 angry, 4 surprise, 5 love, 6 sleepy, 7 confused
inline std::atomic<bool> listening{false};
inline uint32_t Now() {return static_cast<uint32_t>(esp_timer_get_time()/1000);}
// Mean absolute deviation from frame DC offset; sample every fourth PCM value.
inline int Level(const int16_t* pcm, size_t n) {
    if (!pcm || !n) return 0;
    int64_t sum=0; size_t count=0;
    for(size_t i=0;i<n;i+=4){sum+=pcm[i];++count;}
    const int mean=static_cast<int>(sum/static_cast<int64_t>(count));
    uint64_t total=0;
    for(size_t i=0;i<n;i+=4){const int d=int(pcm[i])-mean;total+=static_cast<unsigned>(d<0?-d:d);}
    return static_cast<int>(total/count);
}
inline void ListenState(bool on) {
    listening.store(false);
    if(on){last_sound.store(Now());mic_level.store(0);last_mic.store(0);emotion.store(0);}
    listening.store(on);
}
inline void Input(const int16_t* pcm,size_t n) {
    if(!listening.load())return;
    const int level=Level(pcm,n);const uint32_t output=last_output.load();const uint32_t now=Now();
    mic_level.store(level);last_mic.store(now);
    // Ignore playback and its short tail, to avoid treating our own beep as speech.
    if(now-output>300U && level>=threshold.load())last_sound.store(now);
}
inline void Output(const int16_t* pcm,size_t n) {
    speaker_level.store(Level(pcm,n));last_output.store(Now());
}
inline int MicLevel(){const uint32_t last=last_mic.load();return Now()-last<400U?mic_level.load():0;}
inline int SpeakerLevel(){const uint32_t last=last_output.load();return Now()-last<250U?speaker_level.load():0;}
inline bool TimedOut() {
    const int sec=timeout_seconds.load();
    const uint32_t last=last_sound.load();
    return listening.load() && sec>0 && Now()-last>=static_cast<uint32_t>(sec)*1000U;
}
inline void SetEmotion(const char* s) {
    if(!s)return;
    int e=0;
    if(!std::strcmp(s,"happy")||!std::strcmp(s,"joy")||!std::strcmp(s,"laughing")||!std::strcmp(s,"funny")||!std::strcmp(s,"excited"))e=1;
    else if(!std::strcmp(s,"sad")||!std::strcmp(s,"crying")||!std::strcmp(s,"disappointed"))e=2;
    else if(!std::strcmp(s,"angry")||!std::strcmp(s,"annoyed"))e=3;
    else if(!std::strcmp(s,"surprised")||!std::strcmp(s,"shocked"))e=4;
    else if(!std::strcmp(s,"loving")||!std::strcmp(s,"love")||!std::strcmp(s,"kissy"))e=5;
    else if(!std::strcmp(s,"sleepy")||!std::strcmp(s,"relaxed"))e=6;
    else if(!std::strcmp(s,"confused")||!std::strcmp(s,"thinking")||!std::strcmp(s,"embarrassed"))e=7;
    emotion.store(e);
}
} // namespace BuddyActivity
