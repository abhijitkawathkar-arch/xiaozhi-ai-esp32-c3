#pragma once
// AI Desk Buddy Smart Edition V3.5 - experimental mobile controls, eyes, Wi-Fi reselection.
// Add to main/boards/esp32c3-inmp441/; call BuddyMobile::Start()
// after WifiBoard::StartNetwork(). No GPIO or credential changes.
#include "application.h"
#include "../../buddy_activity.h"
#include <mdns.h>
#include "board.h"
#include "audio_codec.h"
#include <wifi_manager.h>
#include <esp_http_server.h>
#include <esp_log.h>
#include <esp_random.h>
#include <esp_system.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <cJSON.h>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <string>
#include <atomic>
#include <vector>
#include <esp_wifi.h>
#include <esp_timer.h>
#include <esp_lvgl_port.h>
#include <lvgl.h>
#include <nvs.h>
#include "settings.h"
#include "wifi_board.h"
#include <esp_lcd_panel_io.h>
#include <ctime>
#include <algorithm>

namespace BuddyMobile {
static constexpr const char* TAG = "BuddyMobile";
static httpd_handle_t server = nullptr;
static constexpr size_t ACCESS_KEY_LEN = 10;
static char access_key[ACCESS_KEY_LEN+1] = {};
static bool load_or_create_access_key() {
    // 32 unambiguous characters; ten independent choices provide 50 bits.
    static constexpr char alphabet[] = "ABCDEFGHJKLMNPQRSTUVWXYZ23456789";
    static_assert(sizeof(alphabet)==33, "Access key alphabet must contain 32 characters");
    nvs_handle_t h;
    esp_err_t err=nvs_open("buddy_mobile",NVS_READWRITE,&h);
    if(err==ESP_OK) {
        size_t n=sizeof(access_key);
        if(nvs_get_str(h,"panel_key",access_key,&n)==ESP_OK && n==sizeof(access_key)) {
            bool valid=true;
            for(size_t i=0;i<ACCESS_KEY_LEN;++i) {
                if(!access_key[i] || !std::strchr(alphabet,access_key[i])) valid=false;
            }
            if(valid) { nvs_close(h); return true; }
        }
    }
    for(size_t i=0;i<ACCESS_KEY_LEN;++i) access_key[i]=alphabet[esp_random() & 31U];
    access_key[ACCESS_KEY_LEN]='\0';
    if(err!=ESP_OK) return false;
    err=nvs_set_str(h,"panel_key",access_key);
    if(err==ESP_OK) err=nvs_commit(h);
    nvs_close(h);
    return err==ESP_OK;
}
static TaskHandle_t worker = nullptr;
static constexpr int PORT = 8080;
static constexpr int MAX_VOLUME = 100; // original driver attenuation retained; raise gradually
static std::atomic<int> volume_result{0}; // 0 none, 1 queued, 2 applied, 3 busy, 4 failure
static std::atomic<int> volume_target{-1};
static std::atomic<int> face_mode{0}; // 0 original, 1 auto, 2 normal, 3 happy, 4 sleepy, 5 surprised, 6 sad, 7 angry, 8 clock, 9 photo
static std::atomic<int> contrast{70}, contrast_applied{-1}, blank_minutes{0};
static std::atomic<bool> screen_enabled{true}, photo_ready{false};
static std::atomic<int> pending_action{0}; // 1 restart, 2 provisioning, 3 reset panel code
static esp_lcd_panel_io_handle_t oled_io=nullptr;
static lv_obj_t *clock_label=nullptr, *date_label=nullptr, *photo_widget=nullptr, *activity_label=nullptr;
static lv_image_dsc_t photo_dsc={};
// 8-byte BGRA palette (black, white) + 1024 bytes of 1-bit image.
alignas(4) static uint8_t photo_data[1032]={0,0,0,255,255,255,255,255};
static bool photo_visible=false;
static void RegisterOled(esp_lcd_panel_io_handle_t io) { oled_io=io; }
static int bounded(int v,int lo,int hi) { return std::max(lo,std::min(hi,v)); }
static bool persist_int(const char* key,int value) {
    nvs_handle_t h; if(nvs_open("buddy_mobile",NVS_READWRITE,&h)!=ESP_OK) return false;
    esp_err_t e=nvs_set_i32(h,key,value); if(e==ESP_OK) e=nvs_commit(h); nvs_close(h); return e==ESP_OK;
}
static void load_photo() {
    nvs_handle_t h; if(nvs_open("buddy_mobile",NVS_READONLY,&h)!=ESP_OK) return;
    size_t n=1024; esp_err_t e=nvs_get_blob(h,"photo",photo_data+8,&n); nvs_close(h);
    photo_ready.store(e==ESP_OK && n==1024);
}
static std::atomic<bool> roaming{false};
static std::atomic<bool> mdns_ready{false}, express{true}, mdns_enabled{true};
static std::atomic<bool> performance{false}; // pause HTTP during active conversation, opt-in
static std::atomic<int> motion{1}; // 0 low motion, 1 expressive
static lv_obj_t *left_brow=nullptr,*right_brow=nullptr;
static lv_obj_t *face_layer=nullptr, *left_eye=nullptr, *right_eye=nullptr, *mouth=nullptr;
static lv_timer_t* eye_timer=nullptr;

// Read only saved SSID names from the existing manager's NVS namespace.
// No credentials are exposed to the browser or written by this function.
static std::vector<std::string> saved_ssids() {
    std::vector<std::string> result;
    nvs_handle_t h;
    if (nvs_open("wifi", NVS_READONLY, &h)!=ESP_OK) return result;
    for (int i=0;i<10;++i) {
        char name[33]={}, key[16]={}; size_t len=sizeof(name);
        if (i==0) std::snprintf(key,sizeof(key),"ssid");
        else std::snprintf(key,sizeof(key),"ssid%d",i);
        if (nvs_get_str(h,key,name,&len)==ESP_OK && name[0]) result.emplace_back(name);
    }
    nvs_close(h); return result;
}

static void eye_style(lv_obj_t* obj, lv_color_t color) {
    lv_obj_remove_style_all(obj);
    lv_obj_set_style_bg_color(obj,color,0);
    lv_obj_set_style_bg_opa(obj,LV_OPA_COVER,0);
    lv_obj_remove_flag(obj,LV_OBJ_FLAG_SCROLLABLE);
}
static void show(lv_obj_t* o, bool yes) {
    if (!o) {
        return;
    }
    const bool hidden=lv_obj_has_flag(o, LV_OBJ_FLAG_HIDDEN);
    if (yes && hidden) {
        lv_obj_remove_flag(o, LV_OBJ_FLAG_HIDDEN);
    } else if (!yes && !hidden) {
        lv_obj_add_flag(o, LV_OBJ_FLAG_HIDDEN);
    }
}
static void release_photo() {
    if(photo_visible && photo_widget) {
        show(photo_widget,false); lv_image_set_src(photo_widget,nullptr);
        lv_image_cache_drop(&photo_dsc); photo_visible=false;
    }
}
static void geometry(lv_obj_t* o,int x,int y,int w,int h,int radius){
    // Avoid unnecessary style invalidation and redraws. LVGL coordinates may lag until layout;
    // keep per-object last geometry in a fixed, allocation-free table.
    struct Entry{lv_obj_t* obj;int x,y,w,h,r;};
    static Entry slots[3]={};
    for(auto& e:slots){if(e.obj && e.obj!=o)continue;
        if(!e.obj || e.w!=w || e.h!=h)lv_obj_set_size(o,w,h);
        if(!e.obj || e.x!=x || e.y!=y)lv_obj_set_pos(o,x,y);
        if(!e.obj || e.r!=radius)lv_obj_set_style_radius(o,radius,0);
        e={o,x,y,w,h,radius};return;
    }
}
static void eye_tick(lv_timer_t* timer) {
    const auto state=Application::GetInstance().GetDeviceState();
    const bool idle=state==kDeviceStateIdle;
    const bool listening=state==kDeviceStateListening;
    const bool speaking=state==kDeviceStateSpeaking;
    const bool connecting=state==kDeviceStateConnecting;
    const bool active=listening || speaking || connecting;
    const uint32_t period=performance.load()?250U:active?125U:150U;
    static uint32_t prior_period=0;
    if(period!=prior_period){lv_timer_set_period(timer,period);prior_period=period;}
    static uint32_t idle_since=lv_tick_get();
    static bool was_idle=false;
    const uint32_t ms=lv_tick_get();
    static auto prior_state=state;
    // Idle really means idle; do not show a fictitious thinking state after timeout.
    const bool waiting=false;
    if (prior_state!=state) {
        ESP_LOGI(TAG,"Display state changed: %d -> %d",int(prior_state),int(state));
        prior_state=state;
    }
    if(!idle || !was_idle) idle_since=ms;
    was_idle=idle;
    const bool timeout=blank_minutes.load()>0 && (ms-idle_since)>=uint32_t(blank_minutes.load())*60000U;
    const bool blank=idle && !waiting && (!screen_enabled.load() || timeout);
    // The LVGL callback is under the port lock. Only send SSD1306 commands on changes.
    static int applied_on=-1; static uint32_t last_io=0;
    const int desired_on=blank?0:1;
    if(oled_io && (ms-last_io)>=500) {
        if(applied_on!=desired_on) {
            last_io=ms;
            if(esp_lcd_panel_io_tx_param(oled_io,desired_on?0xAF:0xAE,nullptr,0)==ESP_OK) applied_on=desired_on;
        }
        int target=contrast.load();
        if(desired_on && contrast_applied.load()!=target) {
            last_io=ms; uint8_t value=uint8_t(target*255/100);
            if(esp_lcd_panel_io_tx_param(oled_io,0x81,&value,1)==ESP_OK)contrast_applied.store(target);
        }
    }
    int mode=face_mode.load();
    // Original screen always returns during setup and network recovery.
    // Every custom mode yields to activity feedback. Original mode keeps the stock display.
    if((active || waiting) && mode!=0)mode=1;
    if(blank || mode==0 || (!idle && !active)) {release_photo();show(face_layer,false);return;}
    if(!face_layer) {
        if(esp_get_free_heap_size()<30000)return;
        auto* display=lv_display_get_default();if(!display)return;
        face_layer=lv_obj_create(lv_display_get_layer_top(display));
        eye_style(face_layer,lv_color_black());lv_obj_set_size(face_layer,128,64);lv_obj_set_pos(face_layer,0,0);
        lv_obj_remove_flag(face_layer,LV_OBJ_FLAG_CLICKABLE);
        left_eye=lv_obj_create(face_layer);right_eye=lv_obj_create(face_layer);mouth=lv_obj_create(face_layer);
        left_brow=lv_obj_create(face_layer);right_brow=lv_obj_create(face_layer);
        for(auto* o:{left_brow,right_brow}){eye_style(o,lv_color_white());lv_obj_set_size(o,18,3);show(o,false);}
        for(auto* o:{left_eye,right_eye,mouth}){eye_style(o,lv_color_white());lv_obj_set_style_radius(o,10,0);}
        clock_label=lv_label_create(face_layer);date_label=lv_label_create(face_layer);
        activity_label=lv_label_create(face_layer);
        for(auto* o:{clock_label,date_label,activity_label}){lv_obj_set_style_text_color(o,lv_color_white(),0);lv_obj_set_style_text_align(o,LV_TEXT_ALIGN_CENTER,0);lv_obj_set_width(o,128);}
#if LV_FONT_MONTSERRAT_24
        lv_obj_set_style_text_font(clock_label,&lv_font_montserrat_24,0);
#endif
        lv_obj_set_pos(clock_label,0,8);lv_obj_set_pos(date_label,0,39);
        lv_obj_set_pos(activity_label,0,49);
        show(activity_label,false);
        photo_widget=lv_image_create(face_layer);lv_obj_set_pos(photo_widget,0,0);
        photo_dsc.header.magic=LV_IMAGE_HEADER_MAGIC;photo_dsc.header.cf=LV_COLOR_FORMAT_I1;
        photo_dsc.header.w=128;photo_dsc.header.h=64;photo_dsc.header.stride=16;
        photo_dsc.data_size=sizeof(photo_data);photo_dsc.data=photo_data;
        show(photo_widget,false);
    }
    show(face_layer,true);
    if(mode!=9)release_photo();
    show(clock_label,mode==8);show(date_label,mode==8);
    show(left_eye,mode<8);show(right_eye,mode<8);
    show(activity_label,mode<8);
    if(mode>=8)show(mouth,false);
    if(mode>=8){show(left_brow,false);show(right_brow,false);}
    if(mode==8) {
        static time_t prev=0;static bool clock_valid=false;
        time_t utc=time(nullptr); bool valid=utc>=1704067200;
        if(valid && (!clock_valid || utc/60!=prev/60)) {
            time_t ist=utc+19800;struct tm t={};gmtime_r(&ist,&t);
            char clock[16],date[24];strftime(clock,sizeof(clock),"%H:%M",&t);strftime(date,sizeof(date),"%d %b %Y IST",&t);
            lv_label_set_text(clock_label,clock);lv_label_set_text(date_label,date);prev=utc;clock_valid=true;
        } else if(!valid) {lv_label_set_text(clock_label,"--:--");lv_label_set_text(date_label,"Time not synced");clock_valid=false;}
        return;
    }
    if(mode==9) {
        // Decoder may use temporary memory; avoid enabling image when heap is tight.
        if(!photo_ready.load() || (!photo_visible && esp_get_free_heap_size()<45000)) {show(face_layer,false);return;}
        if(!photo_visible){lv_image_set_src(photo_widget,&photo_dsc);show(photo_widget,true);photo_visible=true;}
        return;
    }
    // Lightweight animation: smooth gaze, breathing, blink, and distinct activity shapes.
    // No inferred cloud thinking state after returning to idle.
    const char* label=listening?"LISTENING":speaking?"SPEAKING":connecting?"CONNECTING":waiting?"WAITING...":"READY";
    static const char* previous_label=nullptr;
    if (!previous_label || std::strcmp(previous_label,label)!=0) {
        lv_label_set_text(activity_label,label);
        previous_label=label;
    }
    auto wave=[](uint32_t t,int period,int amplitude)->int {
        int phase=int(t%uint32_t(period));
        int half=period/2;
        return ((phase<half?phase:period-phase)*2*amplitude/half)-amplitude;
    };
    int shift=wave(ms,3200,10);
    int h=30+wave(ms,2400,2),w=30,y=8;
    int lh=h,rh=h,ly=y,ry=y;
    bool mouth_on=false, brows_on=false;
    int mw=18,mh=4,my=42;
    if (listening) {
        shift=wave(ms,1800,3);
        w=26;lh=rh=36+wave(ms,1000,3);ly=ry=4;
        if (BuddyActivity::MicLevel()>=BuddyActivity::EffectiveThreshold()) {lh=rh=40;ly=ry=2;}
    } else if (speaking) {
        shift=wave(ms,1400,4);w=30;lh=rh=27+wave(ms,700,3);ly=ry=4;
        const int audio=BuddyActivity::SpeakerLevel();
        mouth_on=true;mw=12+bounded(audio/200,0,14);mh=2+bounded(audio/130,0,10);my=36;
        const int em=express.load()?BuddyActivity::emotion.load():0;
        if(em==1) {lh=rh=17;w=34;ly=ry=14;}
        else if(em==5) {lh=rh=23;w=36;ly=ry=9;shift=wave(ms,1200,2);mw=22;mh=3+bounded(audio/180,0,8);}
        else if(em==2) {lh=21;rh=25;ly=12;ry=8;shift=-4;}
        else if(em==3) {lh=rh=13;ly=ry=18;w=35;brows_on=true;lv_obj_set_pos(left_brow,25,10);lv_obj_set_pos(right_brow,83,10);}
        else if(em==4) {lh=rh=34;w=23;ly=ry=1;}
        else if(em==6) {lh=rh=8;ly=ry=24;}
        else if(em==7) {lh=18;rh=31;ly=15;ry=4;}
    } else if (connecting || waiting) {
        shift=wave(ms,1200,10);w=22;lh=rh=20;ly=ry=11;
        mouth_on=true;mw=5+int((ms/200)%4)*5;mh=3;my=40;
    } else if (mode==3) {
        lh=rh=17+wave(ms,1200,3);w=36;ly=ry=15;mouth_on=true;mw=20;mh=5;my=39;
    } else if (mode==4) {
        lh=rh=5+wave(ms,2000,1);w=34;ly=ry=27;shift=0;
    } else if (mode==5) {
        lh=rh=39;w=24;ly=ry=3;mouth_on=true;mw=8;mh=8;my=42;
    } else if (mode==6) {
        lh=20;rh=25;w=29;ly=18;ry=14;shift=-3;mouth_on=true;mw=15;mh=3;my=42;
    } else if (mode==7) {
        lh=15;rh=15;w=36;ly=ry=19;shift=0;mouth_on=true;mw=20;mh=3;my=39;
    }
    // Brief close/open blink. Keep sleeping eyes and activity progress legible.
    if(idle && motion.load()==0) shift=0;
    const uint32_t blink=ms%3800U;
    if (!connecting && !waiting && mode!=4 && blink<240U) {
        const int scale=blink<120U?int(120U-blink):int(blink-120U);
        int nl=std::max(3,lh*scale/120),nr=std::max(3,rh*scale/120);
        ly+=(lh-nl)/2;ry+=(rh-nr)/2;lh=nl;rh=nr;
    }
    geometry(left_eye,18+shift,ly,w,lh,std::min(10,lh/2));
    geometry(right_eye,78+shift,ry,w,rh,std::min(10,rh/2));
    show(left_brow,brows_on);show(right_brow,brows_on);
    show(mouth,mouth_on);
    if (mouth_on) {
        geometry(mouth,64-mw/2,my,mw,mh,std::min(10,mh/2));
    }
}
static void ensure_eyes() {
    if(eye_timer)return;
    if(lvgl_port_lock(20)) {
        if(lv_display_get_default())eye_timer=lv_timer_create(eye_tick,100,nullptr);
        lvgl_port_unlock();
    }
}

// Opt-in controlled reselection. Blocking scan does not dispatch scan-done
// to the manager. Never change driver credentials or call StopStation here.
static void check_roam() {
    static int64_t last_scan=0;
    static std::string prior_candidate;
    static int confirmations=0;
    auto& app=Application::GetInstance();
    auto& wifi=WifiManager::GetInstance();
    const int64_t now=esp_timer_get_time();
    const int rssi=wifi.GetRssi();
    if (!roaming.load() || app.GetDeviceState()!=kDeviceStateIdle || !wifi.IsConnected() || wifi.IsConfigMode() || rssi==0 || rssi>-72) {
        prior_candidate.clear();confirmations=0;return;
    }
    if (now<180000000LL || now-last_scan<15000000LL || esp_get_free_heap_size()<40000) return;
    last_scan=now;
    const auto current=wifi.GetSsid();
    const auto saved=saved_ssids();
    if (saved.size()<2) return;
    wifi_scan_config_t config={};
    config.scan_type=WIFI_SCAN_TYPE_ACTIVE;
    config.scan_time.active.min=30;config.scan_time.active.max=80;
    esp_err_t e=esp_wifi_scan_start(&config,true);
    if (e!=ESP_OK) {ESP_LOGW(TAG,"Smart Wi-Fi scan: %s",esp_err_to_name(e));return;}
    // Limit memory; ESP-IDF frees the entire scan list when records are read.
    uint16_t count=0;
    if (esp_wifi_scan_get_ap_num(&count)!=ESP_OK || count==0) {esp_wifi_clear_ap_list();return;}
    if (count>24) count=24;
    auto* records=static_cast<wifi_ap_record_t*>(std::calloc(count,sizeof(wifi_ap_record_t)));
    if (!records) {esp_wifi_clear_ap_list();return;}
    std::string best; int best_rssi=-127;
    if (esp_wifi_scan_get_ap_records(&count,records)==ESP_OK) {
        for (uint16_t i=0;i<count;++i) {
            std::string name(reinterpret_cast<const char*>(records[i].ssid));
            if (name==current) continue;
            bool known=false;for (const auto& n:saved) if(n==name){known=true;break;}
            if (known && records[i].rssi>best_rssi) {best=name;best_rssi=records[i].rssi;}
        }
    } else esp_wifi_clear_ap_list();
    std::free(records);
    if (!roaming.load() || !wifi.IsConnected() || wifi.GetSsid()!=current || app.GetDeviceState()!=kDeviceStateIdle || best.empty() || best_rssi< -70 || best_rssi-rssi<10) {
        prior_candidate.clear();confirmations=0;return;
    }
    if (best==prior_candidate) ++confirmations; else {prior_candidate=best;confirmations=1;}
    ESP_LOGI(TAG,"Smart Wi-Fi: %s (%d dBm) -> %s (%d dBm), confirmation %d/2",current.c_str(),rssi,best.c_str(),best_rssi,confirmations);
    if (confirmations>=2) {
        prior_candidate.clear();confirmations=0;
        app.Schedule([](){
            if (roaming.load() && Application::GetInstance().GetDeviceState()==kDeviceStateIdle && WifiManager::GetInstance().IsConnected()) {
                ESP_LOGI(TAG,"Smart Wi-Fi: controlled restart to reselect saved network");
                esp_restart();
            }
        });
    }
}

static const char page[] = R"BUDDY(<!doctype html><html lang="en"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1"><title>AI Desk Buddy V3.5</title>
<style>*{box-sizing:border-box}body{margin:0;background:#0d1421;color:#e8eef9;font:16px system-ui,sans-serif}main{max-width:520px;margin:auto;padding:20px}h1{font-size:28px;margin:0}small,dt{color:#a6b9d3}section{background:#172337;border:1px solid #2e405b;border-radius:16px;padding:16px;margin:14px 0}h2{font-size:18px;margin:0 0 12px}label{display:block;margin:10px 0}button,input,select{font:inherit}input[type=password],select{width:100%;background:#0e1829;color:white;border:1px solid #536987;border-radius:9px;padding:10px}button{background:#8bd8f5;color:#102132;font-weight:650;border:0;padding:10px 13px;border-radius:9px;margin:6px 4px 3px 0}button:disabled{opacity:.45}input[type=range]{width:100%;accent-color:#8bd8f5}dl{display:grid;grid-template-columns:1fr 1fr;gap:8px;margin:0}dd{margin:0;overflow-wrap:anywhere;text-align:right}canvas{width:100%;max-width:256px;height:auto;image-rendering:pixelated;display:block;margin:10px auto;background:#000;border:1px solid #52667f;border-radius:6px}#message{position:sticky;top:0;z-index:3;background:#0d1421;color:#a5e3ff;padding:8px 0;min-height:34px}p{line-height:1.45}nav{display:flex;flex-wrap:wrap;gap:8px}nav a{color:#a5e3ff;font-size:14px}input[type=file]{max-width:100%}[hidden]{display:none!important}</style></head>
<body><main><h1>AI Desk Buddy</h1><small>Smart Edition V3.5 / local controls</small><p id="message" role="status">Enter the access code from the USB serial monitor once.</p>
<section id="login"><h2>Unlock</h2><input id="key" type="password" autocomplete="off" autocapitalize="characters" maxlength="10" aria-label="Access code"><label><input id="remember" type="checkbox" checked> Remember this browser (private devices only)</label><button id="connect">Connect</button></section>
<div id="controls" hidden><nav><a href="#device">Device</a><a href="#display">Display</a><a href="#photo">Photo</a><a href="#audio">Audio</a><a href="#wifi">Wi-Fi</a></nav>
<section id="device"><h2>Device status</h2><dl><dt>Network</dt><dd id="ssid">-</dd><dt>IP</dt><dd id="ip">-</dd><dt>Signal</dt><dd id="rssi">-</dd><dt>Channel</dt><dd id="channel">-</dd><dt>Free heap</dt><dd id="heap">-</dd><dt>Activity</dt><dd id="state">-</dd><dt>Clock</dt><dd id="clockState">-</dd><dt>Local address</dt><dd id="localName">-</dd><dt>Mic level</dt><dd><span id="micLevel">-</span> <meter id="micMeter" min="0" max="4000" value="0"></meter></dd><dt>Speaker level</dt><dd><span id="speakerLevel">-</span> <meter id="speakerMeter" min="0" max="4000" value="0"></meter></dd><dt>Noise floor / trigger</dt><dd id="noiseInfo">-</dd><dt>Quiet time</dt><dd id="quietTime">-</dd><dt>UDP gaps (events / frames)</dt><dd id="packetGaps">-</dd><dt>Late / decode drops</dt><dd id="packetDrops">-</dd><dt>Cloud emotion</dt><dd id="emotion">-</dd><dt>Battery</dt><dd>Not measured</dd></dl><button id="refreshNow">Refresh status</button><button id="listen">Start listening</button><button id="stop">Stop listening</button><button id="restart">Restart device</button></section>
<section id="display"><h2>OLED display</h2><canvas id="eyes" width="128" height="64" aria-label="Display style preview"></canvas><label for="face">Display mode</label><select id="face"><option value="0">Original XiaoZhi</option><option value="1">Automatic robot eyes</option><option value="2">Normal</option><option value="3">Happy</option><option value="4">Sleepy</option><option value="5">Surprised</option><option value="6">Sad</option><option value="7">Angry</option><option value="8">Clock and date (IST)</option><option value="9">Uploaded photo or logo</option></select><button id="applyFace">Apply mode</button><label>Contrast: <b id="contrastText">70%</b><input type="range" min="5" max="100" id="contrast" value="70"></label><label><input type="checkbox" id="screen" checked> Display enabled when idle</label><label for="blank">Turn display off after idle</label><select id="blank"><option value="0">Never</option><option value="1">1 minute</option><option value="3">3 minutes</option><option value="5">5 minutes</option><option value="10">10 minutes</option></select><button id="applyDisplay">Save display settings</button><p><small id="displayStatus">Contrast status pending.</small><br><small>Display wakes during conversation or setup. All custom modes show conversation eyes and status, then restore the selected idle mode.</small></p></section>
<section id="photo"><h2>Photo / logo</h2><p><small>Choose an image from your phone. Conversion to a 128 x 64 one-bit bitmap happens in your browser; only 1024 bytes go to the ESP32. One image is saved.</small></p><input id="file" type="file" accept="image/*"><canvas id="picture" width="128" height="64" aria-label="Monochrome upload preview"></canvas><label>Threshold: <b id="thresholdText">128</b><input type="range" id="threshold" min="0" max="255" value="128"></label><label><input id="invert" type="checkbox"> Invert black and white</label><label><input id="dither" type="checkbox" checked> Dither image</label><button id="upload" disabled>Upload image</button><button id="showPhoto">Show saved image</button><p><small id="photoStatus">-</small></p></section>
<section id="audio"><h2>Speaker volume</h2><p>Current: <b id="current">-</b></p><label>Requested: <b id="selected">30%</b><input type="range" id="volume" min="10" max="100" value="30"></label><button id="apply">Apply volume</button><p><small>10-100% software range, original driver attenuation retained. Increase gradually. A 0.5 W speaker can be overloaded; stop if distorted, hot or rattling. Use a higher-rated speaker for sustained loud playback.</small></p></section>
<section id="wifi"><h2>Smart Wi-Fi</h2><p>Saved networks: <b id="saved">-</b></p><label><input id="roam" type="checkbox"> Automatic stronger-network reselection</label><button id="saveRoam">Save roaming preference</button><button id="provision">Manage Wi-Fi networks</button><p><small>Trial mode: if idle and below -72 dBm, scan for saved networks at least 10 dB better and at least -70 dBm. Two confirmations trigger a restart after at least 3 minutes of uptime. The built-in Wi-Fi manager selects a network on boot; not seamless roaming. Manage Wi-Fi opens the original provisioning hotspot and disconnects this panel. Reconnect to Xiaozhi-XXXX, open 192.168.4.1, and add or manage networks using its available controls. IP may change after restart. The saved access code stays the same.</small></p></section><section id="conversation"><h2>Conversation &amp; animation</h2><label>Quiet listening timeout<select id="listenTimeout"><option value="0">Off</option><option value="15">15 seconds</option><option value="30">30 seconds</option><option value="60">60 seconds</option><option value="90">90 seconds</option></select></label><label>Microphone activity threshold<select id="micThreshold"><option value="15">15 (most sensitive)</option><option value="30">30</option><option value="60">60 (default)</option><option value="120">120</option><option value="250">250 (least sensitive)</option></select></label><label><input type="checkbox" id="adaptive" checked> Auto-calibrate background noise</label><label><input type="checkbox" id="express" checked> Use cloud emotion tags during speech</label><label>Idle gaze motion<select id="motion"><option value="1">Expressive</option><option value="0">Reduced</option></select></label><button id="saveConversation">Save conversation settings</button><label><input type="checkbox" id="mdnsEnabled" checked> Enable aibuddy.local after restart</label><button id="saveHostname">Save hostname preference</button><label><input type="checkbox" id="performance"> Performance mode: pause web panel during conversation</label><button id="savePerformance">Save performance mode</button><p><small>Performance mode frees the HTTP task and sockets while talking; the panel reconnects when idle. Use the physical touch sensor to stop listening. Turn off hostname and restart for additional memory savings. Meters are sampled, not streaming.</small></p><p><small>Timeout applies to automatic listening only; when enabled, a 120-second continuous-listening ceiling also applies. With auto-calibration enabled, the selected threshold is a minimum margin above estimated background noise. Mic level is an experimental sound-activity indicator, not speech recognition; background noise can keep it active, and very quiet speech can be missed. Lower threshold if speech is missed; raise if background noise prevents timeout. Cloud emotions require a supported server tag.</small></p></section><button id="rotateCode">Generate new access code (restart)</button><button id="lock">Log out / forget login</button><p><small>Use only on a trusted private LAN. HTTP is not encrypted. Never expose port 8080 to the internet.</small></p></div></main>
<script>
const $=id=>document.getElementById(id);let key='',busy=false,unlocked=false,volumeWaiting=false,bitmap=null,original=null;let latest=null;
const msg=s=>$('message').textContent=s;
const STORAGE_KEY='buddy-panel-code-v33';
function savedKey(){try{return localStorage.getItem(STORAGE_KEY)||''}catch(e){return ''}}
function rememberKey(){try{if($('remember').checked)localStorage.setItem(STORAGE_KEY,key);else localStorage.removeItem(STORAGE_KEY);return true}catch(e){return false}}
function logout(message){try{localStorage.removeItem(STORAGE_KEY)}catch(e){}$('key').value='';key='';unlocked=false;volumeWaiting=false;$('controls').hidden=true;$('login').hidden=false;msg(message)}
async function call(path,options={}){const ctrl=new AbortController(),timer=setTimeout(()=>ctrl.abort(),5000);try{const r=await fetch(path,{...options,signal:ctrl.signal,cache:'no-store',headers:{'X-Buddy-Key':key,...(options.headers||{})}});if(!r.ok){const e=Error(await r.text()||('HTTP '+r.status));e.status=r.status;throw e;}return await r.json()}finally{clearTimeout(timer)}}
function applyStatus(s,initial){latest=s;$('ssid').textContent=s.ssid;$('ip').textContent=s.ip;$('rssi').textContent=s.rssi+' dBm';$('channel').textContent=s.channel;$('heap').textContent=Math.round(s.heap/1024)+' KB';$('state').textContent=s.listening?'Listening':s.speaking?'Speaking':s.connecting?'Connecting':s.idle?'Idle':'Busy';$('clockState').textContent=s.clock_ready?'Synced':'Not synced';$('localName').textContent=s.mdns?'aibuddy.local:8080':'Use IP address';$('micLevel').textContent=s.mic_level;$('speakerLevel').textContent=s.speaker_level;$('micMeter').value=s.mic_level;$('speakerMeter').value=s.speaker_level;$('noiseInfo').textContent=s.noise_floor+' / '+s.effective_threshold;$('quietTime').textContent=Math.floor(s.quiet_ms/1000)+' s';$('packetGaps').textContent=s.gap_events+' / '+s.gap_frames;$('packetDrops').textContent=s.late_frames+' / '+s.decode_drops;$('emotion').textContent=['Neutral','Happy','Sad','Angry','Surprised','Love','Sleepy','Confused'][s.emotion]||'Neutral';$('current').textContent=s.volume+'%';if(s.idle)$('saved').textContent=s.saved.join(', ')||'None reported';$('apply').disabled=!s.idle||s.volume_result===1;$('listen').disabled=!s.idle;$('stop').disabled=!s.listening;$('restart').disabled=!s.idle;$('provision').disabled=!s.idle;$('rotateCode').disabled=!s.idle;$('upload').disabled=!s.idle||!bitmap;$('showPhoto').disabled=!s.photo;$('photoStatus').textContent=s.photo?'Saved image present.':'No saved image.';$('applyDisplay').disabled=!s.oled;$('displayStatus').textContent=s.oled?'Driver contrast: '+(s.contrast_applied<0?'pending':s.contrast_applied+'%'):'OLED contrast hook unavailable.';
if(volumeWaiting&&s.volume_result!==1){msg(s.volume_result===2&&s.volume===s.volume_target?'Driver confirmed '+s.volume+'%':s.volume_result===3?'Device became busy; retry when idle.':'Volume not confirmed.');volumeWaiting=false}
if(initial){$('performance').checked=s.performance;$('adaptive').checked=s.adaptive;$('mdnsEnabled').checked=s.mdns_enabled;$('listenTimeout').value=s.listen_timeout;$('micThreshold').value=s.mic_threshold;$('express').checked=s.express;$('motion').value=s.motion;$('roam').checked=s.roaming;$('face').value=s.face;$('volume').value=Math.min(100,Math.max(10,s.volume));$('selected').textContent=$('volume').value+'%';$('contrast').value=s.contrast;$('contrastText').textContent=s.contrast+'%';$('screen').checked=s.screen;$('blank').value=s.blank_minutes;$('login').hidden=true;$('controls').hidden=false;unlocked=true;preview();msg('Connected.')}}
async function refresh(initial=false){if(busy||!key)return;busy=true;try{applyStatus(await call('/api/status'),initial);if(initial&&!rememberKey())msg('Connected. Browser could not save login.');else if($('message').textContent.startsWith('Connection:'))msg('Connected.')}catch(e){if(e.status===401){logout('Access code not accepted. Enter the current code.')}else{msg('Connection: '+e.message);if(initial)key=''}}finally{busy=false}}
async function post(path,value,message,binary=false){if(busy){msg('Status refresh in progress; press again.');return false}busy=true;try{await call(path,{method:'POST',body:binary?value:String(value),headers:{'Content-Type':binary?'application/octet-stream':'text/plain'}});msg(message);return true}catch(e){if(e.status===401)logout('Session not accepted. Enter your access code.');else msg(e.message);return false}finally{busy=false;setTimeout(()=>refresh(),600)}}
$('connect').onclick=()=>{if(busy)return;key=$('key').value.trim().toUpperCase();if(!/^[A-HJ-NP-Z2-9]{10}$/.test(key)){key='';msg('Enter the 10-character access code.');return;}$('key').value='';refresh(true)};$('key').onkeydown=e=>{if(e.key==='Enter')$('connect').click()};$('rotateCode').onclick=()=>{if(confirm('Generate a new access code? USB serial monitor is needed after restart.'))post('/api/action',5,'Access-code reset requested. Watch USB serial monitor.')};$('lock').onclick=()=>{if(!busy)logout('Logged out. Saved login cleared.')};
$('volume').oninput=()=>$('selected').textContent=$('volume').value+'%';$('apply').onclick=async()=>{if(await post('/api/volume',$('volume').value,'Waiting for audio driver confirmation...'))volumeWaiting=true};$('saveRoam').onclick=()=>post('/api/roaming',$('roam').checked?1:0,'Wi-Fi preference saved.');$('applyFace').onclick=()=>post('/api/face',$('face').value,'Display mode saved.');$('contrast').oninput=()=>$('contrastText').textContent=$('contrast').value+'%';$('applyDisplay').onclick=()=>post('/api/display',$('contrast').value.padStart(3,'0')+($('screen').checked?'1':'0')+$('blank').value.padStart(2,'0'),'Display settings saved.');$('showPhoto').onclick=async()=>{if(await post('/api/face',9,'Saved image selected.')){$('face').value='9';preview()}};
$('refreshNow').onclick=()=>refresh();$('savePerformance').onclick=()=>post('/api/action',$('performance').checked?8:9,'Performance mode saved.');$('saveHostname').onclick=()=>post('/api/action',$('mdnsEnabled').checked?6:7,'Hostname preference saved. Restart to apply.');$('saveConversation').onclick=()=>post('/api/conversation',$('listenTimeout').value.padStart(2,'0')+$('micThreshold').value.padStart(3,'0')+($('express').checked?'1':'0')+$('motion').value+($('adaptive').checked?'1':'0'),'Conversation settings saved.');$('listen').onclick=()=>post('/api/action',1,'Automatic listening requested.');$('stop').onclick=()=>post('/api/action',2,'Stop listening requested.');$('restart').onclick=()=>{if(confirm('Restart AI Buddy? Its IP address may change.'))post('/api/action',3,'Restart requested. Check serial monitor for new address.')};$('provision').onclick=()=>{if(confirm('Enter Wi-Fi setup? This disconnects the mobile panel.'))post('/api/action',4,'Wi-Fi setup requested. Connect to Xiaozhi hotspot.')};
function preview(){const c=$('eyes').getContext('2d'),m=+$('face').value;c.fillStyle='#000';c.fillRect(0,0,128,64);c.fillStyle='#fff';if(m===8||m===9||m===0){c.font='12px sans-serif';c.textAlign='center';c.fillText(m===8?'12:34 IST':m===9?'PHOTO / LOGO':'XIAOZHI',64,36);return}let h=m===4?5:m===3?20:m===5?44:m===6?22:m===7?16:36,y=m===4?31:m===3?19:m===5?7:m===6?25:m===7?23:12,w=m===7?36:m===5?25:29;for(const x of [20,79]){c.beginPath();if(c.roundRect)c.roundRect(x,y,w,h,Math.min(10,h/2));else c.rect(x,y,w,h);c.fill()}if([3,6,7].includes(m))c.fillRect(55,49,18,4)}$('face').onchange=preview;
$('file').onchange=()=>{const f=$('file').files[0];if(!f)return;if(f.size>20*1024*1024){msg('Select an image under 20 MB.');return}const url=URL.createObjectURL(f),img=new Image();img.onload=()=>{const ctx=$('picture').getContext('2d',{willReadFrequently:true});ctx.fillStyle='#000';ctx.fillRect(0,0,128,64);const k=Math.min(128/img.width,64/img.height),w=Math.max(1,Math.round(img.width*k)),h=Math.max(1,Math.round(img.height*k));ctx.drawImage(img,Math.floor((128-w)/2),Math.floor((64-h)/2),w,h);original=ctx.getImageData(0,0,128,64);URL.revokeObjectURL(url);convert()};img.onerror=()=>{URL.revokeObjectURL(url);msg('Could not decode this image.')};img.src=url};
function convert(){const t=+$('threshold').value;$('thresholdText').textContent=t;if(!original)return;const ctx=$('picture').getContext('2d'),out=ctx.createImageData(128,64),g=new Float32Array(8192);bitmap=new Uint8Array(1024);for(let i=0;i<8192;i++){const p=i*4;g[i]=.299*original.data[p]+.587*original.data[p+1]+.114*original.data[p+2]}for(let y=0;y<64;y++)for(let x=0;x<128;x++){const i=y*128+x,p=i*4,white=g[i]>=t,v=white?255:0,err=g[i]-v;if($('dither').checked){if(x<127)g[i+1]+=err*7/16;if(y<63){if(x>0)g[i+127]+=err*3/16;g[i+128]+=err*5/16;if(x<127)g[i+129]+=err/16}}const bit=$('invert').checked?!white:white;if(bit)bitmap[i>>3]|=128>>(i&7);out.data[p]=out.data[p+1]=out.data[p+2]=bit?255:0;out.data[p+3]=255}ctx.putImageData(out,0,0);$('upload').disabled=!latest?.idle}
for(const n of ['threshold','invert','dither'])$(n).oninput=convert;$('upload').onclick=async()=>{if(bitmap&&await post('/api/photo',bitmap,'Image uploaded and stored. Select Show saved image.',true))$('showPhoto').disabled=false};let pollCount=0;setInterval(()=>{if(unlocked&&!document.hidden && (!latest||latest.idle||(++pollCount%2===0)))refresh()},6000);preview();
const remembered=savedKey();if(remembered){$('key').value=remembered;key=remembered;msg('Checking saved login...');refresh(true).then(()=>{if(unlocked)$('key').value='';})}
</script></body></html>
)BUDDY";

static esp_err_t reply(httpd_req_t* req, const char* status, const char* body) {
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, body);
}
static bool authorized(httpd_req_t* req) {
    auto& wifi = WifiManager::GetInstance();
    if (!wifi.IsConnected() || wifi.IsConfigMode()) {
        reply(req, "503 Service Unavailable", "Wi-Fi is not ready.");
        return false;
    }
    char supplied[ACCESS_KEY_LEN+1] = {};
    if (httpd_req_get_hdr_value_len(req, "X-Buddy-Key") != ACCESS_KEY_LEN ||
        httpd_req_get_hdr_value_str(req, "X-Buddy-Key", supplied, sizeof(supplied)) != ESP_OK ||
        std::strcmp(supplied, access_key) != 0) {
        reply(req, "401 Unauthorized", "Incorrect access key. Use the current serial monitor key.");
        return false;
    }
    return true;
}
static esp_err_t home(httpd_req_t* req) {
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, page, sizeof(page)-1);
}
static esp_err_t status(httpd_req_t* req) {
    if (!authorized(req)) return ESP_OK;
    auto& wifi = WifiManager::GetInstance();
    auto* codec = Board::GetInstance().GetAudioCodec();
    cJSON* root = cJSON_CreateObject();
    if (!root) return reply(req, "503 Service Unavailable", "Low memory.");
    cJSON_AddStringToObject(root, "ssid", wifi.GetSsid().c_str());
    cJSON_AddStringToObject(root, "ip", wifi.GetIpAddress().c_str());
    cJSON_AddNumberToObject(root, "rssi", wifi.GetRssi());
    cJSON_AddNumberToObject(root, "channel", wifi.GetChannel());
    cJSON_AddNumberToObject(root, "heap", esp_get_free_heap_size());
    cJSON_AddNumberToObject(root, "volume", codec ? codec->output_volume() : 0);
    cJSON_AddBoolToObject(root, "idle", Application::GetInstance().GetDeviceState() == kDeviceStateIdle);
    cJSON_AddNumberToObject(root,"volume_result",volume_result.load());
    cJSON_AddNumberToObject(root,"volume_target",volume_target.load());
    cJSON_AddBoolToObject(root,"roaming",roaming.load());
    cJSON_AddNumberToObject(root,"face",face_mode.load());
    cJSON_AddNumberToObject(root,"contrast",contrast.load());
    cJSON_AddNumberToObject(root,"contrast_applied",contrast_applied.load());
    cJSON_AddBoolToObject(root,"oled",oled_io!=nullptr);
    cJSON_AddBoolToObject(root,"screen",screen_enabled.load());
    cJSON_AddNumberToObject(root,"blank_minutes",blank_minutes.load());
    cJSON_AddBoolToObject(root,"photo",photo_ready.load());
    cJSON_AddBoolToObject(root,"listening",Application::GetInstance().GetDeviceState()==kDeviceStateListening);
    cJSON_AddBoolToObject(root,"speaking",Application::GetInstance().GetDeviceState()==kDeviceStateSpeaking);
    cJSON_AddBoolToObject(root,"connecting",Application::GetInstance().GetDeviceState()==kDeviceStateConnecting);
    cJSON_AddBoolToObject(root,"clock_ready",time(nullptr)>=1704067200);
    cJSON_AddBoolToObject(root,"mdns",mdns_ready.load());
    cJSON_AddBoolToObject(root,"mdns_enabled",mdns_enabled.load());
    cJSON_AddNumberToObject(root,"mic_level",BuddyActivity::MicLevel());
    cJSON_AddNumberToObject(root,"speaker_level",BuddyActivity::SpeakerLevel());
    cJSON_AddNumberToObject(root,"noise_floor",BuddyActivity::noise_floor.load());
    cJSON_AddNumberToObject(root,"effective_threshold",BuddyActivity::EffectiveThreshold());
    cJSON_AddNumberToObject(root,"quiet_ms",BuddyActivity::QuietMs());
    cJSON_AddNumberToObject(root,"gap_events",BuddyActivity::gap_events.load());
    cJSON_AddNumberToObject(root,"gap_frames",BuddyActivity::gap_frames.load());
    cJSON_AddNumberToObject(root,"late_frames",BuddyActivity::late_frames.load());
    cJSON_AddNumberToObject(root,"decode_drops",BuddyActivity::decode_drops.load());
    cJSON_AddBoolToObject(root,"adaptive",BuddyActivity::adaptive.load());
    cJSON_AddBoolToObject(root,"performance",performance.load());
    cJSON_AddNumberToObject(root,"emotion",BuddyActivity::emotion.load());
    cJSON_AddNumberToObject(root,"listen_timeout",BuddyActivity::timeout_seconds.load());
    cJSON_AddNumberToObject(root,"mic_threshold",BuddyActivity::threshold.load());
    cJSON_AddBoolToObject(root,"express",express.load());
    cJSON_AddNumberToObject(root,"motion",motion.load());
    cJSON* names=cJSON_AddArrayToObject(root,"saved");
    if (names && Application::GetInstance().GetDeviceState()==kDeviceStateIdle) for (const auto& name:saved_ssids()) cJSON_AddItemToArray(names,cJSON_CreateString(name.c_str()));
    char* json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!json) return reply(req, "503 Service Unavailable", "Low memory.");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t result = httpd_resp_sendstr(req, json);
    cJSON_free(json);
    return result;
}
static esp_err_t volume(httpd_req_t* req) {
    if (!authorized(req)) return ESP_OK;
    if (req->content_len < 1 || req->content_len > 3)
        return reply(req, "400 Bad Request", "Enter a volume between 10 and 100.");
    char buf[4] = {};
    size_t received = 0;
    while (received < req->content_len) {
        int n = httpd_req_recv(req, buf + received, req->content_len - received);
        if (n <= 0) return ESP_FAIL;
        received += n;
    }
    for (size_t i=0; i<received; ++i) {
        if (buf[i]<'0' || buf[i]>'9')
            return reply(req, "400 Bad Request", "Invalid volume.");
    }
    int value = std::atoi(buf);
    if (value < 10 || value > MAX_VOLUME)
        return reply(req, "400 Bad Request", "Volume must be between 10 and 100.");
    auto& app = Application::GetInstance();
    if (app.GetDeviceState() != kDeviceStateIdle)
        return reply(req, "409 Conflict", "Apply volume when the AI Buddy is idle.");
    if (volume_result.load()==1) return reply(req,"409 Conflict","Previous volume request still pending.");
    volume_target.store(value);volume_result.store(1);
    ESP_LOGI(TAG,"Mobile volume requested: %d",value);
    app.Schedule([value]() {
        if (Application::GetInstance().GetDeviceState()!=kDeviceStateIdle) {
            volume_result.store(3);ESP_LOGW(TAG,"Volume deferred: device busy");return;
        }
        auto* codec=Board::GetInstance().GetAudioCodec();
        if (!codec) {volume_result.store(4);return;}
        if (codec->output_volume()!=value) codec->SetOutputVolume(value);
        int actual=codec->output_volume();
        volume_result.store(actual==value?2:4);
        ESP_LOGI(TAG,"Mobile volume verified: requested %d, actual %d",value,actual);
    });
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, "{\"queued\":true}");
}
static int single_digit(httpd_req_t* req) {
    char c=0;
    if(req->content_len!=1 || httpd_req_recv(req,&c,1)!=1 || c<'0'||c>'9') return -1;
    return c-'0';
}
static esp_err_t face(httpd_req_t* req) {
    if (!authorized(req)) return ESP_OK;
    int v=single_digit(req);
    if(v<0||v>9) return reply(req,"400 Bad Request","Invalid face mode.");
    if(v==9&&!photo_ready.load())return reply(req,"409 Conflict","Upload an image first.");
    if(!persist_int("face",v))return reply(req,"503 Service Unavailable","Could not save display setting.");
    face_mode.store(v);ESP_LOGI(TAG,"Mobile display mode: %d",v);
    httpd_resp_set_type(req,"application/json");return httpd_resp_sendstr(req,"{\"ok\":true}");
}
static esp_err_t roam_setting(httpd_req_t* req) {
    if(!authorized(req)) return ESP_OK;
    int v=single_digit(req);
    if(v<0||v>1) return reply(req,"400 Bad Request","Invalid roaming setting.");
    // Persist in a separate namespace; do not touch network credentials.
    if(!persist_int("roam",v))return reply(req,"503 Service Unavailable","Could not save Wi-Fi setting.");
    roaming.store(v!=0);ESP_LOGI(TAG,"Smart Wi-Fi enabled: %d",v);
    httpd_resp_set_type(req,"application/json");return httpd_resp_sendstr(req,"{\"ok\":true}");
}
static esp_err_t json_ok(httpd_req_t* req) {
    httpd_resp_set_type(req,"application/json");httpd_resp_set_hdr(req,"Cache-Control","no-store");return httpd_resp_sendstr(req,"{\"ok\":true}");
}
static bool read_exact(httpd_req_t* req,void* dest,size_t n) {
    if(req->content_len!=n)return false;
    auto* p=static_cast<char*>(dest);size_t received=0;
    while(received<n){int r=httpd_req_recv(req,p+received,n-received);if(r<=0)return false;received+=r;}return true;
}
static esp_err_t display_settings(httpd_req_t* req) {
    if(!authorized(req))return ESP_OK;
    // Compact fixed-size ASCII protocol: contrast(3 digits), screen(1), timeout minutes(2).
    char b[7]={};if(!read_exact(req,b,6))return reply(req,"400 Bad Request","Invalid display settings.");
    for(int i=0;i<6;++i)if(b[i]<'0'||b[i]>'9')return reply(req,"400 Bad Request","Invalid display settings.");
    int c=(b[0]-'0')*100+(b[1]-'0')*10+b[2]-'0',on=b[3]-'0',minutes=(b[4]-'0')*10+b[5]-'0';
    if(c<5||c>100||on>1||(minutes!=0&&minutes!=1&&minutes!=3&&minutes!=5&&minutes!=10))return reply(req,"400 Bad Request","Invalid display settings.");
    if(!oled_io)return reply(req,"409 Conflict","OLED hardware hook not installed.");
    if(!persist_int("contrast",c)||!persist_int("screen",on)||!persist_int("blank_min",minutes))return reply(req,"503 Service Unavailable","Could not save display settings.");
    contrast.store(c);screen_enabled.store(on!=0);blank_minutes.store(minutes);return json_ok(req);
}
static esp_err_t upload_photo(httpd_req_t* req) {
    if(!authorized(req))return ESP_OK;
    if(Application::GetInstance().GetDeviceState()!=kDeviceStateIdle)return reply(req,"409 Conflict","Upload when idle.");
    if(req->content_len!=1024 || esp_get_free_heap_size()<35000)return reply(req,"400 Bad Request","Expected 1024 bytes; sufficient free RAM required.");
    uint8_t* buf=static_cast<uint8_t*>(std::malloc(1024));if(!buf)return reply(req,"503 Service Unavailable","Low memory.");
    if(!read_exact(req,buf,1024)){std::free(buf);return reply(req,"400 Bad Request","Incomplete bitmap.");}
    nvs_handle_t h;esp_err_t e=nvs_open("buddy_mobile",NVS_READWRITE,&h);
    if(e==ESP_OK){e=nvs_set_blob(h,"photo",buf,1024);if(e==ESP_OK)e=nvs_commit(h);nvs_close(h);}
    if(e!=ESP_OK){std::free(buf);return reply(req,"503 Service Unavailable","Could not save bitmap.");}
    if(!lvgl_port_lock(100)){std::free(buf);return reply(req,"503 Service Unavailable","Image saved; reboot to load it.");}
    release_photo();std::memcpy(photo_data+8,buf,1024);photo_ready.store(true);lvgl_port_unlock();std::free(buf);
    return json_ok(req);
}
static esp_err_t action(httpd_req_t* req) {
    if(!authorized(req))return ESP_OK;
    int v=single_digit(req);auto& app=Application::GetInstance();auto state=app.GetDeviceState();
    if(v==1 && state==kDeviceStateIdle){app.ToggleChatState();return json_ok(req);}
    if(v==2 && state==kDeviceStateListening){app.StopListening();return json_ok(req);}
    if((v==8||v==9) && state==kDeviceStateIdle) {
        if(!persist_int("perf",v==8?1:0))return reply(req,"503 Service Unavailable","Could not save performance preference.");
        performance.store(v==8);ESP_LOGI(TAG,"Performance mode: %d",v==8);return json_ok(req);
    }
    if(v==6||v==7) {
        if(!persist_int("mdns_on",v==6?1:0))return reply(req,"503 Service Unavailable","Could not save hostname preference.");
        mdns_enabled.store(v==6);return json_ok(req);
    }
    if((v==3||v==4||v==5) && state==kDeviceStateIdle) {
        int expected=0;if(!pending_action.compare_exchange_strong(expected,v==3?1:v==4?2:3))return reply(req,"409 Conflict","Another action pending.");
        return json_ok(req);
    }
    return reply(req,"409 Conflict","Action unavailable in current device state.");
}
static esp_err_t conversation_settings(httpd_req_t* req) {
    if(!authorized(req))return ESP_OK;
    char b[9]={};if(!read_exact(req,b,8))return reply(req,"400 Bad Request","Invalid conversation settings.");
    for(int i=0;i<8;++i)if(b[i]<'0'||b[i]>'9')return reply(req,"400 Bad Request","Invalid settings.");
    const int sec=(b[0]-'0')*10+b[1]-'0', th=(b[2]-'0')*100+(b[3]-'0')*10+b[4]-'0', em=b[5]-'0', mot=b[6]-'0', adapt=b[7]-'0';
    if((sec!=0&&sec!=15&&sec!=30&&sec!=60&&sec!=90)||(th!=15&&th!=30&&th!=60&&th!=120&&th!=250)||em>1||mot>1||adapt>1)return reply(req,"400 Bad Request","Invalid settings values.");
    if(!persist_int("listen_sec",sec)||!persist_int("mic_th",th)||!persist_int("express",em)||!persist_int("motion",mot)||!persist_int("adaptive",adapt))return reply(req,"503 Service Unavailable","Could not save settings.");
    BuddyActivity::timeout_seconds.store(sec);BuddyActivity::threshold.store(th);express.store(em!=0);motion.store(mot);BuddyActivity::adaptive.store(adapt!=0);
    ESP_LOGI(TAG,"Conversation settings: quiet=%d s threshold=%d adaptive=%d",sec,th,adapt);
    return json_ok(req);
}
static void start_mdns() {
    if(!mdns_enabled.load() || mdns_ready.load() || esp_get_free_heap_size()<55000)return;
    static bool attempted=false;
    if(attempted)return;
    attempted=true;
    esp_err_t err=mdns_init();
    if(err!=ESP_OK){ESP_LOGW(TAG,"mDNS init: %s; use IP",esp_err_to_name(err));return;}
    err=mdns_hostname_set("aibuddy");
    if(err==ESP_OK){
        mdns_ready.store(true);
        ESP_LOGI(TAG,"Local panel: http://aibuddy.local:%d",PORT);
        // Hostname resolution is sufficient; skip optional DNS-SD advertisement.
    } else ESP_LOGW(TAG,"mDNS hostname: %s; use IP",esp_err_to_name(err));
}
static bool start_server() {
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.server_port = PORT;
    cfg.ctrl_port = 32769;
    cfg.max_open_sockets = 2;
    cfg.max_uri_handlers = 9;
    cfg.stack_size = 5120;
    cfg.lru_purge_enable = true;
    cfg.recv_wait_timeout = 3;
    cfg.send_wait_timeout = 3;
    if (httpd_start(&server, &cfg) != ESP_OK) {server=nullptr;return false;}
    httpd_uri_t routes[9] = {};
    routes[0].uri="/"; routes[0].method=HTTP_GET; routes[0].handler=home;
    routes[1].uri="/api/status"; routes[1].method=HTTP_GET; routes[1].handler=status;
    routes[2].uri="/api/volume"; routes[2].method=HTTP_POST; routes[2].handler=volume;
    routes[3].uri="/api/face"; routes[3].method=HTTP_POST; routes[3].handler=face;
    routes[4].uri="/api/roaming"; routes[4].method=HTTP_POST; routes[4].handler=roam_setting;
    routes[5].uri="/api/display"; routes[5].method=HTTP_POST; routes[5].handler=display_settings;
    routes[6].uri="/api/photo"; routes[6].method=HTTP_POST; routes[6].handler=upload_photo;
    routes[7].uri="/api/action"; routes[7].method=HTTP_POST; routes[7].handler=action;
    routes[8].uri="/api/conversation"; routes[8].method=HTTP_POST; routes[8].handler=conversation_settings;
    for (auto& route: routes) {
        if (httpd_register_uri_handler(server, &route) != ESP_OK) {
            httpd_stop(server); server=nullptr; return false;
        }
    }
    return true;
}
static void task(void*) {
    {Settings cfg("buddy_mobile",false);roaming.store(cfg.GetInt("roam",0)!=0);
        face_mode.store(bounded(cfg.GetInt("face",0),0,9));contrast.store(bounded(cfg.GetInt("contrast",70),5,100));
        screen_enabled.store(cfg.GetInt("screen",1)!=0);blank_minutes.store(bounded(cfg.GetInt("blank_min",0),0,10));
        BuddyActivity::timeout_seconds.store(bounded(cfg.GetInt("listen_sec",30),0,90));
        BuddyActivity::threshold.store(bounded(cfg.GetInt("mic_th",60),15,250));
        BuddyActivity::adaptive.store(cfg.GetInt("adaptive",1)!=0);performance.store(cfg.GetInt("perf",0)!=0);
        express.store(cfg.GetInt("express",1)!=0);mdns_enabled.store(cfg.GetInt("mdns_on",1)!=0);motion.store(bounded(cfg.GetInt("motion",1),0,1));}
    load_photo();
    ESP_LOGI(TAG,"Smart Edition V3.5 trial; roaming %s",roaming.load()?"enabled":"disabled");
    std::string previous_ip;
    int cycles=0;
    bool key_ready=false;
    unsigned busy_cycles=0;
    bool panel_paused=false;
    while (true) {
        auto& wifi=WifiManager::GetInstance();
        bool connected=wifi.IsConnected() && !wifi.IsConfigMode();
        if (connected) {
            const auto state=Application::GetInstance().GetDeviceState();
            const bool active=state==kDeviceStateListening||state==kDeviceStateSpeaking||state==kDeviceStateConnecting;
            if(performance.load() && active){if(busy_cycles<3)++busy_cycles;}else busy_cycles=0;
            if(server && busy_cycles>=2){
                if(httpd_stop(server)==ESP_OK){server=nullptr;panel_paused=true;ESP_LOGI(TAG,"Performance: HTTP paused; heap %lu",static_cast<unsigned long>(esp_get_free_heap_size()));}
            }
            auto ip=wifi.GetIpAddress();
            if (!server && Application::GetInstance().GetDeviceState()==kDeviceStateIdle && esp_get_free_heap_size()>30000) {
                if (!key_ready) {
                    if(!load_or_create_access_key()) {
                        ESP_LOGW(TAG,"Could not persist panel code; this boot uses a temporary code");
                    }
                    key_ready=true;
                }
                if (start_server()) {
                    ESP_LOGI(TAG,"Mobile panel: http://%s:%d",ip.c_str(),PORT);
                    if(panel_paused){panel_paused=false;ESP_LOGI(TAG,"Performance: HTTP resumed");}
                    else ESP_LOGI(TAG,"Mobile access key (private): %s",access_key);
                } else ESP_LOGW(TAG,"Mobile HTTP start failed; will retry");
            }
            if (server && Application::GetInstance().GetDeviceState()==kDeviceStateIdle)start_mdns();
            if (server && ip!=previous_ip) {
                ESP_LOGI(TAG,"Current panel address: http://%s:%d",ip.c_str(),PORT);
                previous_ip=ip;
            }
            if (++cycles>=15) {
                cycles=0;
                ESP_LOGI(TAG,"Wi-Fi: %s | RSSI %d dBm | channel %d | heap %lu",
                    wifi.GetSsid().c_str(),wifi.GetRssi(),wifi.GetChannel(),static_cast<unsigned long>(esp_get_free_heap_size()));
            }
        } else {
            if (server) {httpd_stop(server);server=nullptr;}
            previous_ip.clear();cycles=0;busy_cycles=0;panel_paused=false;
        }
        if (connected) {
            ensure_eyes();
            int a=pending_action.exchange(0);
            if(a) {Application::GetInstance().Schedule([a](){
                if(Application::GetInstance().GetDeviceState()!=kDeviceStateIdle)return;
                if(a==1)esp_restart();
                else if(a==2)static_cast<WifiBoard&>(Board::GetInstance()).EnterWifiConfigMode();
                else if(a==3) {
                    nvs_handle_t h;
                    esp_err_t e=nvs_open("buddy_mobile",NVS_READWRITE,&h);
                    if(e==ESP_OK) {
                        e=nvs_erase_key(h,"panel_key");
                        if(e==ESP_OK || e==ESP_ERR_NVS_NOT_FOUND)e=nvs_commit(h);
                        nvs_close(h);
                    }
                    if(e==ESP_OK){ESP_LOGI(TAG,"Panel code reset; restarting");esp_restart();}
                    else ESP_LOGW(TAG,"Panel code reset failed: %s",esp_err_to_name(e));
                }
            });} else check_roam();
        }
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}
static void Start() {
    if (!worker && xTaskCreate(task,"buddy_mobile",4096,nullptr,1,&worker)!=pdPASS) {
        worker=nullptr;
        ESP_LOGW(TAG,"Mobile control task could not start");
    }
}
} // namespace BuddyMobile
