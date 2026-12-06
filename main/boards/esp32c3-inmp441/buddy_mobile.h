#pragma once
// AI Desk Buddy Smart Edition - mobile control, phase 1.
// Add to main/boards/esp32c3-inmp441/; call BuddyMobile::Start()
// after WifiBoard::StartNetwork(). No GPIO or credential changes.
#include "application.h"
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

namespace BuddyMobile {
static constexpr const char* TAG = "BuddyMobile";
static httpd_handle_t server = nullptr;
static char access_key[17] = {};
static TaskHandle_t worker = nullptr;
static constexpr int PORT = 8080;
static constexpr int MAX_VOLUME = 50; // initial conservative UI limit, not a power rating

static const char page[] = R"BUDDY(<!doctype html>
<html lang="en"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1"><title>AI Desk Buddy</title>
<style>
*{box-sizing:border-box}body{margin:0;background:#0d1421;color:#e8eef9;font:16px system-ui,sans-serif}main{max-width:480px;margin:auto;padding:22px}h1{font-size:27px;margin:0}small{color:#9caec7}section{background:#172337;border:1px solid #2e405b;border-radius:16px;padding:18px;margin:16px 0}h2{font-size:17px;margin:0 0 14px}label{display:block;margin:10px 0}input,button{font:inherit}input[type=password]{width:100%;background:#0e1829;color:white;border:1px solid #536987;border-radius:9px;padding:12px}button{background:#8bd8f5;color:#102132;font-weight:bold;border:0;padding:11px 15px;border-radius:9px;margin-top:10px}button:disabled{opacity:.5}input[type=range]{width:100%;accent-color:#8bd8f5}dl{display:grid;grid-template-columns:1fr 1fr;gap:11px;margin:0}dd{margin:0;overflow-wrap:anywhere;text-align:right}dt{color:#a8bad1}#message{min-height:24px;color:#9cdff6}#controls[hidden]{display:none}p{line-height:1.5}
</style></head><body><main><h1>AI Desk Buddy</h1><small>Smart Edition / Phase 1</small>
<section id="login"><h2>Unlock mobile controls</h2><label for="key">Access key from USB serial monitor</label><input id="key" type="password" autocomplete="off" maxlength="16"><button id="connect">Connect</button></section>
<div id="controls" hidden><section><h2>Wi-Fi and device</h2><dl><dt>Network</dt><dd id="ssid">-</dd><dt>Signal</dt><dd id="rssi">-</dd><dt>Quality</dt><dd id="quality">-</dd><dt>IP address</dt><dd id="ip">-</dd><dt>Channel</dt><dd id="channel">-</dd><dt>Free heap</dt><dd id="heap">-</dd><dt>Activity</dt><dd id="state">-</dd></dl><p><small>Wi-Fi status refreshes every five seconds. Automatic roaming is not enabled in this build.</small></p></section>
<section><h2>Speaker volume</h2><p>Current: <strong id="current">-</strong></p><label for="volume">New volume: <strong id="selected">30%</strong></label><input type="range" id="volume" min="10" max="50" value="30"><button id="apply">Apply volume</button><p><small>Initial range: 10-50%. Apply while idle. Existing audio gain is unchanged.</small></p></section><button id="lock">Lock controls</button></div><p id="message" role="status"></p><small>Local network only. Do not expose this page to the internet.</small></main>
<script>
const $=id=>document.getElementById(id);let key='',busy=false,unlocked=false;
function message(s){$('message').textContent=s}
async function call(path,options={}){const r=await fetch(path,{...options,cache:'no-store',headers:{'X-Buddy-Key':key,...(options.headers||{})}});if(!r.ok){throw Error(await r.text()||('HTTP '+r.status))}return r.json()}
async function refresh(initial=false){if(busy||!key)return;busy=true;try{const s=await call('/api/status');$('ssid').textContent=s.ssid;$('rssi').textContent=s.rssi+' dBm';$('quality').textContent=s.rssi>=-60?'Strong':s.rssi>=-70?'Good':s.rssi>=-80?'Weak':'Very weak';$('ip').textContent=s.ip;$('channel').textContent=s.channel;$('heap').textContent=Math.round(s.heap/1024)+' KB';$('state').textContent=s.idle?'Idle':'Busy';$('current').textContent=s.volume+'%';$('apply').disabled=!s.idle;if(initial){$('volume').value=Math.min(50,Math.max(10,s.volume));$('selected').textContent=$('volume').value+'%';$('login').hidden=true;$('controls').hidden=false;unlocked=true;message('Connected.');}}catch(e){message(e.message);if(initial)key='';}finally{busy=false}}
$('connect').onclick=()=>{key=$('key').value.trim();$('key').value='';refresh(true)};
$('key').onkeydown=e=>{if(e.key==='Enter')$('connect').click()};
$('volume').oninput=()=>$('selected').textContent=$('volume').value+'%';
$('apply').onclick=async()=>{if(busy)return;busy=true;try{await call('/api/volume',{method:'POST',body:$('volume').value,headers:{'Content-Type':'text/plain'}});message('Volume update requested.');}catch(e){message(e.message)}finally{busy=false;setTimeout(()=>refresh(),500)}};
$('lock').onclick=()=>{key='';unlocked=false;$('controls').hidden=true;$('login').hidden=false;message('Locked.');};
setInterval(()=>{if(unlocked&&!document.hidden)refresh()},5000);
</script></body></html>)BUDDY";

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
    char supplied[17] = {};
    if (httpd_req_get_hdr_value_len(req, "X-Buddy-Key") != 16 ||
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
        return reply(req, "400 Bad Request", "Enter a volume between 10 and 50.");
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
        return reply(req, "400 Bad Request", "Volume must be between 10 and 50.");
    auto& app = Application::GetInstance();
    if (app.GetDeviceState() != kDeviceStateIdle)
        return reply(req, "409 Conflict", "Apply volume when the AI Buddy is idle.");
    app.Schedule([value]() {
        if (Application::GetInstance().GetDeviceState() != kDeviceStateIdle) return;
        auto* codec = Board::GetInstance().GetAudioCodec();
        if (codec && codec->output_volume() != value) codec->SetOutputVolume(value);
    });
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, "{\"queued\":true}");
}
static bool start_server() {
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.server_port = PORT;
    cfg.ctrl_port = 32769;
    cfg.max_open_sockets = 2;
    cfg.max_uri_handlers = 3;
    cfg.lru_purge_enable = true;
    cfg.recv_wait_timeout = 3;
    cfg.send_wait_timeout = 3;
    if (httpd_start(&server, &cfg) != ESP_OK) {server=nullptr;return false;}
    httpd_uri_t routes[3] = {};
    routes[0].uri="/"; routes[0].method=HTTP_GET; routes[0].handler=home;
    routes[1].uri="/api/status"; routes[1].method=HTTP_GET; routes[1].handler=status;
    routes[2].uri="/api/volume"; routes[2].method=HTTP_POST; routes[2].handler=volume;
    for (auto& route: routes) {
        if (httpd_register_uri_handler(server, &route) != ESP_OK) {
            httpd_stop(server); server=nullptr; return false;
        }
    }
    return true;
}
static void task(void*) {
    std::string previous_ip;
    int cycles=0;
    bool key_ready=false;
    while (true) {
        auto& wifi=WifiManager::GetInstance();
        bool connected=wifi.IsConnected() && !wifi.IsConfigMode();
        if (connected) {
            auto ip=wifi.GetIpAddress();
            if (!server && Application::GetInstance().GetDeviceState()==kDeviceStateIdle && esp_get_free_heap_size()>30000) {
                if (!key_ready) {
                    std::snprintf(access_key,sizeof(access_key),"%08lx%08lx",
                        static_cast<unsigned long>(esp_random()),static_cast<unsigned long>(esp_random()));
                    key_ready=true;
                }
                if (start_server()) {
                    ESP_LOGI(TAG,"Mobile panel: http://%s:%d",ip.c_str(),PORT);
                    ESP_LOGI(TAG,"Mobile access key (private): %s",access_key);
                } else ESP_LOGW(TAG,"Mobile HTTP start failed; will retry");
            }
            if (server && ip!=previous_ip) {
                ESP_LOGI(TAG,"Current panel address: http://%s:%d",ip.c_str(),PORT);
                previous_ip=ip;
            }
            if (++cycles>=8) {
                cycles=0;
                ESP_LOGI(TAG,"Wi-Fi: %s | RSSI %d dBm | channel %d | heap %lu",
                    wifi.GetSsid().c_str(),wifi.GetRssi(),wifi.GetChannel(),static_cast<unsigned long>(esp_get_free_heap_size()));
            }
        } else {
            if (server) {httpd_stop(server);server=nullptr;}
            previous_ip.clear();cycles=0;
        }
        vTaskDelay(pdMS_TO_TICKS(2000));
    }
}
static void Start() {
    if (!worker && xTaskCreate(task,"buddy_mobile",4096,nullptr,1,&worker)!=pdPASS) {
        worker=nullptr;
        ESP_LOGW(TAG,"Mobile control task could not start");
    }
}
} // namespace BuddyMobile
