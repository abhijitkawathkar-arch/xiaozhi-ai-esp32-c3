#pragma once
// Smart Edition V3.5: shared, bounded audio telemetry. No new audio queues.
#include <atomic>
#include <cstdint>
#include <cstddef>
#include <cstring>
#include <esp_timer.h>

namespace BuddyActivity {
inline std::atomic<int> timeout_seconds{30}, threshold{60};
inline std::atomic<int> mic_level{0}, speaker_level{0}, noise_floor{0};
inline std::atomic<uint32_t> last_sound{0}, last_mic{0}, last_output{0}, listen_start{0}, epoch{0};
inline std::atomic<uint32_t> gap_events{0}, gap_frames{0}, late_frames{0}, decode_drops{0}, outside_speech{0};
inline std::atomic<int> emotion{0};
inline std::atomic<bool> listening{false}, adaptive{true};
inline uint32_t Now(){return static_cast<uint32_t>(esp_timer_get_time()/1000);}
// Bound both passes to 256 samples; 32-bit accumulators safely cover this range.
inline int Level(const int16_t* pcm, size_t n){
    if(!pcm || !n)return 0;
    const size_t step=(n+255)/256>4?(n+255)/256:4;
    int32_t sum=0;size_t count=0;
    for(size_t i=0;i<n;i+=step){sum+=pcm[i];++count;}
    const int mean=sum/static_cast<int32_t>(count);
    uint32_t total=0;
    for(size_t i=0;i<n;i+=step){int d=int(pcm[i])-mean;total+=static_cast<unsigned>(d<0?-d:d);}
    return static_cast<int>(total/count);
}
inline int EffectiveThreshold(){
    const int base=threshold.load(), floor=noise_floor.load();
    if(!adaptive.load())return base;
    const int margin=floor/2>base?floor/2:base;
    return floor+margin;
}
inline void ListenState(bool on){
    listening.store(false);
    if(on){const uint32_t now=Now();listen_start.store(now);last_sound.store(now);mic_level.store(0);last_mic.store(0);noise_floor.store(0);emotion.store(0);epoch.fetch_add(1);}
    listening.store(on);
}
inline void Input(const int16_t* pcm,size_t n){
    if(!listening.load() || !pcm || !n)return;
    // These local variables belong exclusively to the audio input callback.
    static uint32_t seen=0, window=0, prior=0;
    static int low=32767, hits=0;
    const uint32_t generation=epoch.load(), now=Now();
    if(generation!=seen){seen=generation;window=now;prior=now;low=32767;hits=0;}
    const int level=Level(pcm,n);
    if(!listening.load() || epoch.load()!=generation)return;
    mic_level.store(level);last_mic.store(now);
    const uint32_t output=last_output.load();
    if(output && now-output<450U){hits=0;return;}
    if(level<low)low=level;
    if(now-window>=1000U){
        int floor=noise_floor.load();
        // Low-envelope estimate; follow quieter frames promptly and rising noise slowly.
        if(floor==0 || low<floor)floor=low;else floor+=(low-floor+3)/4;
        noise_floor.store(floor>12000?12000:floor);
        window=now;low=32767;
    }
    if(now-prior>250U)hits=0;
    prior=now;
    if(level>=EffectiveThreshold()){
        if(hits<3)++hits;
        if(hits>=3 && listening.load() && epoch.load()==generation)last_sound.store(now);
    }else hits=0;
}
inline void Output(const int16_t* pcm,size_t n){speaker_level.store(Level(pcm,n));last_output.store(Now());}
inline int MicLevel(){return listening.load() && Now()-last_mic.load()<400U?mic_level.load():0;}
inline int SpeakerLevel(){return Now()-last_output.load()<250U?speaker_level.load():0;}
inline uint32_t QuietMs(){return listening.load()?Now()-last_sound.load():0;}
inline uint32_t ListenMs(){return listening.load()?Now()-listen_start.load():0;}
// 0 disabled/not elapsed, 1 quiet threshold, 2 maximum continuous listening.
// Ceiling applies only when a timeout is enabled; never interrupts speaking/manual mode.
inline int TimeoutReason(){const int sec=timeout_seconds.load();if(!listening.load()||sec<=0)return 0;
    if(ListenMs()>=120000U)return 2;
    return QuietMs()>=static_cast<uint32_t>(sec)*1000U?1:0;
}
inline bool TimedOut(){return TimeoutReason()!=0;}
inline bool NoteGap(uint32_t missing){gap_frames.fetch_add(missing);const uint32_t n=gap_events.fetch_add(1)+1;return n==1 || n%16==0;}
inline bool NoteLate(){const uint32_t n=late_frames.fetch_add(1)+1;return n==1 || n%16==0;}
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
