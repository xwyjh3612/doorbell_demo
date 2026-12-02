#include "voice_wifi.h"

#include "app_config.h"
#include "common.h"
#include "webrtc_mqtt.h"
#include "otaupgrade.h"
#include "esp_event.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "nvs.h"
#include "mbedtls/gcm.h"
#include "mbedtls/ecdh.h"
#include "mbedtls/md.h"
#include "mbedtls/platform_util.h"
#include <lwip/sockets.h>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>

namespace {
constexpr char tag[] = "VOICE_WIFI";
constexpr char storage[] = "voice_wifi";
constexpr int64_t second = 1000000;
constexpr int64_t setup_window = 5 * 60 * second;
constexpr char setup_address[] = "192.168.4.1";
enum class Setup { Ready, Trying, Saved, Failed, StorageError };
struct Credentials { char ssid[33]; char password[65]; };

std::atomic<uint32_t> ip{0};
std::atomic<unsigned> link_epoch{0};
std::atomic<bool> requested{false};
std::atomic<Setup> state{Setup::Ready};
std::atomic<bool> ap_running{false};
QueueHandle_t submissions;
esp_netif_t *sta, *ap;
httpd_handle_t portal;
char form_token[25];
std::mutex ble_guard;
uint8_t ble_key[32];
std::string ble_nonce, ble_transaction;
// Keep the HKDF/AAD label and packet layout compatible with existing apps.
constexpr char session_label[]="voice-wifi-button-v2";
struct BleSetupSession {
    int64_t deadline;
    bool submitted;
    uint8_t key[32], point[65], iv[12];
};
BleSetupSession ble_session{};
void clear_ble_session(){mbedtls_platform_zeroize(&ble_session,sizeof(ble_session));}

const char *setup_state() {
    const char *values[] = {"ready", "trying", "saved", "failed", "storage"};
    return values[static_cast<int>(state.load())];
}

bool submit_credentials(const Credentials &c) {
    auto prev = state.load();
    if (prev == Setup::Trying || prev == Setup::Saved || ota_is_in_progress() ||
        webrtc_get_call_state() != CALL_STATE_IDLE || !state.compare_exchange_strong(prev, Setup::Trying)) return false;
    if (xQueueSend(submissions, &c, 0) == pdTRUE) return true;
    state.store(prev);
    return false;
}

bool valid(const Credentials &c)
{
    const auto ssid = strnlen(c.ssid, sizeof(c.ssid));
    const auto password = strnlen(c.password, sizeof(c.password));
    if (ssid == 0 || ssid > 32 || (password && (password < 8 || password > 64))) return false;
    if (password == 64 && strspn(c.password, "0123456789abcdefABCDEF") != 64) return false;
    return true;
}

Credentials load()
{
    Credentials c{};
    nvs_handle_t h;
    if (nvs_open(storage, NVS_READONLY, &h) != ESP_OK) return c;
    size_t size = sizeof(c);
    const bool ok = nvs_get_blob(h, "station", &c, &size) == ESP_OK && size == sizeof(c) && valid(c);
    nvs_close(h);
    return ok ? c : Credentials{};
}

bool save(const Credentials &c)
{
    nvs_handle_t h;
    if (nvs_open(storage, NVS_READWRITE, &h) != ESP_OK) return false;
    const bool ok = nvs_set_blob(h, "station", &c, sizeof(c)) == ESP_OK && nvs_commit(h) == ESP_OK;
    nvs_close(h);
    return ok;
}

void random_hex(char (&out)[25])
{
    uint8_t bytes[12];
    esp_fill_random(bytes, sizeof(bytes));
    for (unsigned i = 0; i < sizeof(bytes); ++i) snprintf(out + 2*i, 3, "%02x", bytes[i]);
}

void setup_password(char (&out)[25])
{
    nvs_handle_t h;
    if (nvs_open(storage, NVS_READWRITE, &h) != ESP_OK) { random_hex(out); return; }
    size_t size=sizeof(out);
    if (nvs_get_str(h,"setup_key",out,&size)!=ESP_OK || size!=sizeof(out) ||
        strspn(out,"0123456789abcdef")!=24) {
        random_hex(out);
        if (nvs_set_str(h,"setup_key",out)!=ESP_OK || nvs_commit(h)!=ESP_OK)
            ESP_LOGW(tag,"本次热点密码未持久化");
    }
    nvs_close(h);
}

void set_ip(uint32_t address)
{
    if (ip.exchange(address)!=address) ++link_epoch;
}

bool ap_request(httpd_req_t *req)
{
    sockaddr_storage local{};
    socklen_t size = sizeof(local);
    esp_netif_ip_info_t info{};
    char host[24];
    if (!ap_running.load() || esp_netif_get_ip_info(ap,&info)!=ESP_OK ||
        getsockname(httpd_req_to_sockfd(req),reinterpret_cast<sockaddr*>(&local),&size)!=0 ||
        httpd_req_get_hdr_value_str(req,"Host",host,sizeof(host))!=ESP_OK ||
        (strcmp(host,setup_address) && strcmp(host,"192.168.4.1:80"))) return false;
    if (local.ss_family==AF_INET) return reinterpret_cast<sockaddr_in*>(&local)->sin_addr.s_addr==info.ip.addr;
#if CONFIG_LWIP_IPV6
    if (local.ss_family==AF_INET6) {
        const auto &v6=reinterpret_cast<sockaddr_in6*>(&local)->sin6_addr;
        return IN6_IS_ADDR_V4MAPPED(&v6) && memcmp(v6.s6_addr+12,&info.ip.addr,4)==0;
    }
#endif
    return false;
}

esp_err_t page(httpd_req_t *req)
{
    if (!ap_request(req)) return httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, nullptr);
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    static constexpr char head[] = R"html(<!doctype html><html lang="zh-CN"><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1"><title>语音对讲 · Wi-Fi 配网</title>
<style>body{background:#edf4f6;color:#10273b;font:16px system-ui;margin:0;padding:20px}main{margin:6vh auto;max-width:400px;background:#fff;border-radius:18px;padding:24px}h1{font-size:25px}label{display:block;margin:16px 0}input,button{box-sizing:border-box;width:100%;padding:12px;margin-top:6px;border:1px solid #bacbd1;border-radius:8px;font:inherit}button{background:#08675f;color:#fff;border:0}button:disabled{opacity:.55}p{line-height:1.5}</style>
<main><h1>语音对讲 · Wi-Fi 配网</h1><p>请输入家中或办公室的 2.4 GHz Wi-Fi。这台设备会先试连，成功后自动保存。</p>
<form id="f"><label>Wi-Fi 名称<input name="ssid" required maxlength="32" autocomplete="off"></label>
<label>Wi-Fi 密码<input name="password" type="password" maxlength="64" autocomplete="new-password" placeholder="开放网络可留空"></label>
<button>连接</button></form><p id="s" role="status"></p></main><script>const token=')html";
    static constexpr char tail[] = R"html(';
const f=document.querySelector('#f'),s=document.querySelector('#s'),b=f.querySelector('button');
const labels={ready:'请输入 Wi-Fi 信息。',trying:'正在连接路由器，请保持连接设备热点…',
saved:'Wi-Fi 已保存，热点即将关闭。请让手机回到原网络，再打开语音对讲。',
failed:'连接失败，请检查名称和密码，确认路由器支持 2.4 GHz 后重试。',storage:'已经连到路由器，但未能保存，请重试。'};
async function refresh(){try{const r=await fetch('/status',{cache:'no-store'});if(!r.ok)return;
const k=await r.text();s.textContent=labels[k]||'';b.disabled=k==='trying'||k==='saved';
if(k!=='saved')setTimeout(refresh,1000);}catch(e){setTimeout(refresh,1500);}}
f.onsubmit=async e=>{e.preventDefault();b.disabled=true;try{const r=await fetch('/join',{method:'POST',
body:new URLSearchParams({...Object.fromEntries(new FormData(f)),token})});
if(!r.ok){s.textContent='无法提交。请检查 Wi-Fi 名称、密码，或等当前通话结束。';b.disabled=false;}
else {f.elements.password.value='';s.textContent=labels.trying;}}catch(e){s.textContent='请重新连接设备热点后重试。';b.disabled=false;}};
refresh();</script></html>)html";
    if (httpd_resp_send_chunk(req, head, sizeof(head)-1) != ESP_OK ||
        httpd_resp_sendstr_chunk(req, form_token) != ESP_OK ||
        httpd_resp_send_chunk(req, tail, sizeof(tail)-1) != ESP_OK) return ESP_FAIL;
    return httpd_resp_send_chunk(req, nullptr, 0);
}

esp_err_t status(httpd_req_t *req)
{
    if (!ap_request(req)) return httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, nullptr);
    httpd_resp_set_type(req, "text/plain");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, setup_state());
}

bool form_value(char *out, size_t size, const char *first, const char *last)
{
    auto hex = [](char c) { return c>='0'&&c<='9' ? c-'0' : c>='a'&&c<='f' ? c-'a'+10 : c>='A'&&c<='F' ? c-'A'+10 : -1; };
    for (; first < last; ++first) {
        unsigned char c = *first;
        if (c == '%') {
            if (last-first < 3 || hex(first[1]) < 0 || hex(first[2]) < 0) return false;
            c = 16*hex(first[1])+hex(first[2]); first += 2;
        } else if (c == '+') c = ' ';
        if (!c || size <= 1) return false;
        *out++ = c; --size;
    }
    *out = '\0';
    return true;
}

esp_err_t join(httpd_req_t *req)
{
    if (!ap_request(req)) return httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, nullptr);
    char form[336], token[sizeof(form_token)]{};
    Credentials c{};
    bool ok = req->content_len && req->content_len < sizeof(form);
    size_t count = 0;
    while (ok && count < req->content_len) {
        int n = httpd_req_recv(req, form+count, req->content_len-count);
        if (n <= 0) { ok = false; break; }
        count += n;
    }
    form[count] = '\0';
    if (memchr(form, 0, count)) ok = false;
    unsigned fields = 0;
    for (const char *p = form; ok && *p;) {
        const char *end = strchr(p, '&'); if (!end) end = form+count;
        if (end-p >= 5 && strncmp(p,"ssid=",5)==0 && !(fields&1)) { fields|=1; ok=form_value(c.ssid,sizeof(c.ssid),p+5,end); }
        else if (end-p >= 9 && strncmp(p,"password=",9)==0 && !(fields&2)) { fields|=2; ok=form_value(c.password,sizeof(c.password),p+9,end); }
        else if (end-p >= 6 && strncmp(p,"token=",6)==0 && !(fields&4)) { fields|=4; ok=form_value(token,sizeof(token),p+6,end); }
        else ok=false;
        p = *end ? end+1 : end;
    }
    if (!ok || fields != 7 || strcmp(token, form_token) || !valid(c))
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, nullptr);

    if (!submit_credentials(c)) {
        httpd_resp_set_status(req, "503 Service Unavailable");
        return httpd_resp_sendstr(req, "busy");
    }
    return httpd_resp_sendstr(req, "trying");
}

bool open_portal()
{
    if (portal) return true;
    char hotspot[32], password[25];
    const auto *id = app_config_get()->device_id;
    const size_t length = strlen(id);
    snprintf(hotspot, sizeof(hotspot), "VI-Setup-%s", id+(length>6?length-6:0));
    setup_password(password);
    random_hex(form_token);
    wifi_config_t cfg{};
    memcpy(cfg.ap.ssid, hotspot, strlen(hotspot)); cfg.ap.ssid_len = strlen(hotspot);
    memcpy(cfg.ap.password, password, sizeof(password));
    cfg.ap.authmode = WIFI_AUTH_WPA2_PSK; cfg.ap.max_connection = 2;
    httpd_config_t http = HTTPD_DEFAULT_CONFIG();
    http.max_open_sockets = 3; http.lru_purge_enable = true;
    http.recv_wait_timeout = 3; http.send_wait_timeout = 3;
    if (esp_wifi_set_mode(WIFI_MODE_APSTA) != ESP_OK || esp_wifi_set_config(WIFI_IF_AP, &cfg) != ESP_OK ||
        httpd_start(&portal, &http) != ESP_OK) {
        esp_wifi_set_mode(WIFI_MODE_STA);
        return false;
    }
    const httpd_uri_t routes[] = {{.uri="/",.method=HTTP_GET,.handler=page,.user_ctx=nullptr},
        {.uri="/status",.method=HTTP_GET,.handler=status,.user_ctx=nullptr},
        {.uri="/join",.method=HTTP_POST,.handler=join,.user_ctx=nullptr}};
    for (const auto &route : routes) if (httpd_register_uri_handler(portal,&route)!=ESP_OK) {
        httpd_stop(portal); portal=nullptr; esp_wifi_set_mode(WIFI_MODE_STA); return false;
    }
    state.store(Setup::Ready);
    ap_running.store(true);
    {
        std::lock_guard<std::mutex> lock(ble_guard);
        const std::string material=std::string("voice-wifi-v1|")+password;
        mbedtls_md(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256),
            reinterpret_cast<const uint8_t*>(material.data()),material.size(),ble_key);
        ble_nonce.clear(); ble_transaction.clear();clear_ble_session();
    }
    voice_wifi_ble_window(true);
    ESP_LOGI(tag, "配网热点：%s  热点密码：%s  浏览器：http://%s", hotspot, password, setup_address);
    return true;
}

void close_portal()
{
    if (!portal) return;
    ap_running.store(false);
    voice_wifi_ble_window(false);
    {
        std::lock_guard<std::mutex> lock(ble_guard);
        mbedtls_platform_zeroize(ble_key,sizeof(ble_key));ble_nonce.clear();ble_transaction.clear();clear_ble_session();
    }
    httpd_stop(portal);
    portal = nullptr;
    esp_wifi_set_mode(WIFI_MODE_STA);
}

void events(void *, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && (id == WIFI_EVENT_STA_DISCONNECTED || id == WIFI_EVENT_STA_STOP)) set_ip(0);
    if (base == IP_EVENT && id == IP_EVENT_STA_LOST_IP) set_ip(0);
    if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const auto *e = static_cast<ip_event_got_ip_t*>(data);
        if (e->esp_netif == sta) set_ip(e->ip_info.ip.addr);
    }
}

bool associate(const Credentials &c)
{
    set_ip(0);
    esp_wifi_disconnect();
    if (!valid(c)) return false;
    wifi_config_t config{};
    memcpy(config.sta.ssid, c.ssid, strlen(c.ssid));
    memcpy(config.sta.password, c.password, strlen(c.password));
    config.sta.threshold.authmode = c.password[0] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    if (esp_wifi_set_config(WIFI_IF_STA, &config) != ESP_OK) return false;
    return esp_wifi_connect() == ESP_OK;
}

void worker(void *)
{
    Credentials saved = load(), incoming{}, trial{};
    int64_t end = 0, next = 0, expires = 0, next_auto = 0;
    unsigned failures = 0;
    bool full_attempt = false;
    requested.store(!valid(saved));
    for (;;) {
        const auto now = esp_timer_get_time();
        if (requested.exchange(false) && open_portal()) {
            expires = now+setup_window; next_auto = now+30*60*second;
        }
        if (xQueueReceive(submissions, &incoming, 0) == pdTRUE) {
            voice_call_lock();
            if (webrtc_get_call_state() == CALL_STATE_IDLE && !ota_is_in_progress() && associate(incoming)) {
                trial = incoming; end = now+25*second;
            } else { state.store(Setup::Failed); next=0; full_attempt=false; }
            voice_call_unlock();
        }
        if (end) {
            wifi_ap_record_t connected{};
            if (ip.load() && esp_wifi_sta_get_ap_info(&connected)==ESP_OK &&
                strncmp(reinterpret_cast<const char*>(connected.ssid), trial.ssid, sizeof(trial.ssid))==0) {
                if (save(trial)) {
                    saved=trial; state.store(Setup::Saved); expires=now+7*second;
                } else { state.store(Setup::StorageError); associate(saved); }
                end=0; next=now+20*second; full_attempt=false; failures=0;
            } else if (now >= end) {
                associate(saved);
                end=0; next=now+20*second; full_attempt=false;
                state.store(Setup::Failed); expires=now+setup_window;
            }
        } else if (ip.load()) {
            failures=0; full_attempt=false; next=0;
        } else if (valid(saved) && now>=next) {
            if (full_attempt && failures<10) ++failures;
            associate(saved); full_attempt=true;
            const unsigned shift = failures>3 ? 3 : failures;
            next=now+(12<<shift)*second;
            if (failures>=10 && !portal && now>=next_auto && open_portal()) {
                expires=now+setup_window; next_auto=now+30*60*second;
            }
        }
        if (portal && now>=expires && state.load()!=Setup::Trying) close_portal();
        vTaskDelay(pdMS_TO_TICKS(100));
    }
}
}

extern "C" esp_err_t voice_wifi_start()
{
    auto rc = esp_netif_init();
    if (rc != ESP_OK && rc != ESP_ERR_INVALID_STATE) return rc;
    rc = esp_event_loop_create_default();
    if (rc != ESP_OK && rc != ESP_ERR_INVALID_STATE) return rc;
    sta = esp_netif_create_default_wifi_sta();
    ap = esp_netif_create_default_wifi_ap();
    if (!sta || !ap) return ESP_ERR_NO_MEM;
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    if ((rc=esp_wifi_init(&cfg)) != ESP_OK || (rc=esp_wifi_set_storage(WIFI_STORAGE_RAM)) != ESP_OK ||
        (rc=esp_wifi_set_mode(WIFI_MODE_STA)) != ESP_OK ||
        (rc=esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, events, nullptr)) != ESP_OK ||
        (rc=esp_event_handler_register(IP_EVENT, ESP_EVENT_ANY_ID, events, nullptr)) != ESP_OK ||
        (rc=esp_wifi_start()) != ESP_OK || (rc=esp_wifi_set_ps(WIFI_PS_NONE)) != ESP_OK) return rc;
    submissions=xQueueCreate(1,sizeof(Credentials));
    return submissions && xTaskCreate(worker,"wifi_config",6144,nullptr,5,nullptr)==pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
}

extern "C" void voice_wifi_request_setup() { requested.store(true); }
extern "C" bool voice_wifi_ready() { return voice_wifi_ipv4() != 0; }
extern "C" uint32_t voice_wifi_ipv4() { return state.load()==Setup::Trying ? 0 : ip.load(); }
extern "C" unsigned voice_wifi_link_epoch() { return link_epoch.load(); }

void voice_wifi_ble_new_link() {
    std::lock_guard<std::mutex> lock(ble_guard);ble_nonce.clear();clear_ble_session();
}

std::string voice_wifi_ble_session_read() {
    std::lock_guard<std::mutex> lock(ble_guard);
    if(!ap_running.load())return {};
    const auto &s=ble_session;
    if(!s.deadline)return std::string("\x02\x00",2)+app_config_get()->device_id;
    // Once sent, report this session's result even if the handshake has expired.
    uint8_t phase=s.submitted?static_cast<uint8_t>(state.load())+2
               :esp_timer_get_time()>=s.deadline?7:2;
    std::string reply(2+sizeof(s.point)+sizeof(s.iv)+32,'\0');
    reply[0]=2;reply[1]=phase;
    memcpy(reply.data()+2,s.point,sizeof(s.point));
    memcpy(reply.data()+2+sizeof(s.point),s.iv,sizeof(s.iv));
    if(mbedtls_md_hmac(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256),s.key,sizeof(s.key),
                        reinterpret_cast<const uint8_t*>(reply.data()),reply.size()-32,
                        reinterpret_cast<uint8_t*>(reply.data()+reply.size()-32))!=0)return {};
    return reply;
}

bool voice_wifi_ble_session_write(const std::string& packet) {
    if(packet.empty())return false;
    std::lock_guard<std::mutex> lock(ble_guard);
    auto &s=ble_session;
    if(!ap_running.load())return false;
    const auto *wire=reinterpret_cast<const uint8_t*>(packet.data());
    if(wire[0]==1&&packet.size()==66&&wire[1]==4) {
        if(s.deadline||state.load()==Setup::Trying||state.load()==Setup::Saved||
           webrtc_get_call_state()!=CALL_STATE_IDLE||ota_is_in_progress())return false;
        mbedtls_ecp_group group;mbedtls_ecp_point client,local;mbedtls_mpi secret,private_key;
        mbedtls_ecp_group_init(&group);mbedtls_ecp_point_init(&client);mbedtls_ecp_point_init(&local);
        mbedtls_mpi_init(&secret);mbedtls_mpi_init(&private_key);
        auto rng=[](void*,unsigned char* out,size_t size)->int{esp_fill_random(out,size);return 0;};
        int rc=mbedtls_ecp_group_load(&group,MBEDTLS_ECP_DP_SECP256R1);
        if(rc==0)rc=mbedtls_ecp_point_read_binary(&group,&client,wire+1,65);
        if(rc==0)rc=mbedtls_ecp_check_pubkey(&group,&client);
        if(rc==0)rc=mbedtls_ecdh_gen_public(&group,&private_key,&local,rng,nullptr);
        if(rc==0)rc=mbedtls_ecdh_compute_shared(&group,&secret,&client,&private_key,rng,nullptr);
        size_t size=0;
        if(rc==0)rc=mbedtls_ecp_point_write_binary(&group,&local,MBEDTLS_ECP_PF_UNCOMPRESSED,&size,s.point,sizeof(s.point));
        uint8_t shared[32]{};
        if(rc==0)rc=mbedtls_mpi_write_binary(&secret,shared,sizeof(shared));
        uint8_t salt[130];memcpy(salt,wire+1,65);memcpy(salt+65,s.point,65);
        if(rc==0&&size==sizeof(s.point)) {
            // HKDF-SHA256 extract + the single 32-byte expand block (RFC 5869).
            uint8_t prk[32],info[sizeof(session_label)];
            memcpy(info,session_label,sizeof(session_label)-1);info[sizeof(info)-1]=1;
            const auto *sha256=mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
            rc=mbedtls_md_hmac(sha256,salt,sizeof(salt),shared,sizeof(shared),prk);
            if(rc==0)rc=mbedtls_md_hmac(sha256,prk,sizeof(prk),info,sizeof(info),s.key);
            mbedtls_platform_zeroize(prk,sizeof(prk));
        } else if(rc==0)rc=-1;
        mbedtls_platform_zeroize(shared,sizeof(shared));mbedtls_mpi_free(&secret);mbedtls_mpi_free(&private_key);
        mbedtls_ecp_point_free(&local);mbedtls_ecp_point_free(&client);mbedtls_ecp_group_free(&group);
        if(rc!=0){clear_ble_session();return false;}
        esp_fill_random(s.iv,sizeof(s.iv));s.deadline=esp_timer_get_time()+30*second;
        return true;
    }
    if(wire[0]!=2||packet.size()<20||packet.size()>115||s.submitted||
       !s.deadline||s.deadline<=esp_timer_get_time())return false;
    // A nonce is valid for exactly one submission, even when the packet is rejected.
    s.deadline=1;
    const size_t length=packet.size()-17;
    uint8_t plain[98]{};
    mbedtls_gcm_context gcm;mbedtls_gcm_init(&gcm);
    auto rc=mbedtls_gcm_setkey(&gcm,MBEDTLS_CIPHER_ID_AES,s.key,256);
    if(rc==0)rc=mbedtls_gcm_auth_decrypt(&gcm,length,s.iv,sizeof(s.iv),reinterpret_cast<const uint8_t*>(session_label),
                      sizeof(session_label)-1,wire+1+length,16,wire+1,plain);
    mbedtls_gcm_free(&gcm);
    Credentials c{};
    const unsigned n=plain[0],p=plain[1];
    const bool shape=rc==0&&n>0&&n<=32&&p<=64&&n+p+2==length&&memchr(plain+2,0,n+p)==nullptr;
    if(shape){memcpy(c.ssid,plain+2,n);memcpy(c.password,plain+2+n,p);}
    s.submitted=shape&&valid(c)&&submit_credentials(c);
    mbedtls_platform_zeroize(plain,sizeof(plain));mbedtls_platform_zeroize(&c,sizeof(c));
    return s.submitted;
}

std::string voice_wifi_ble_read() {
    std::lock_guard<std::mutex> lock(ble_guard);
    if(!ap_running.load())return {};
    if(ble_nonce.empty()){char value[25];random_hex(value);ble_nonce=value;}
    std::string reply=std::string(setup_state())+"|"+app_config_get()->device_id+"|"+ble_nonce+"|"+ble_transaction;
    const std::string message="wifi|"+reply;
    uint8_t digest[32];
    if(mbedtls_md_hmac(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256),ble_key,sizeof(ble_key),
                      reinterpret_cast<const uint8_t*>(message.data()),message.size(),digest)!=0)return {};
    char hex[65];
    for(unsigned i=0;i<sizeof(digest);++i)snprintf(hex+2*i,3,"%02x",digest[i]);
    return reply+"|"+hex;
}

bool voice_wifi_ble_write(const std::string& packet) {
    if(packet.size()<19||packet.size()>114)return false;
    std::lock_guard<std::mutex> lock(ble_guard);
    if(!ap_running.load()||ble_nonce.empty())return false;
    std::string challenge;challenge.swap(ble_nonce);
    uint8_t iv[12],plain[98]{};
    auto digit=[](char c){return c<='9'?c-'0':c-'a'+10;};
    for(unsigned i=0;i<sizeof(iv);++i)iv[i]=16*digit(challenge[2*i])+digit(challenge[2*i+1]);
    const auto length=packet.size()-16;
    const auto *wire=reinterpret_cast<const uint8_t*>(packet.data());
    const std::string aad="wifi-configure|"+std::string(app_config_get()->device_id)+"|"+challenge;
    mbedtls_gcm_context gcm;
    mbedtls_gcm_init(&gcm);
    auto rc=mbedtls_gcm_setkey(&gcm,MBEDTLS_CIPHER_ID_AES,ble_key,256);
    if(rc==0)rc=mbedtls_gcm_auth_decrypt(&gcm,length,iv,sizeof(iv),reinterpret_cast<const uint8_t*>(aad.data()),aad.size(),wire+length,16,wire,plain);
    mbedtls_gcm_free(&gcm);
    Credentials c{};
    const unsigned s=plain[0],p=plain[1];
    const bool shape=rc==0&&s>0&&s<=32&&p<=64&&s+p+2==length&&memchr(plain+2,0,s+p)==nullptr;
    if(shape){memcpy(c.ssid,plain+2,s);memcpy(c.password,plain+2+s,p);}
    const bool accepted=shape&&valid(c)&&submit_credentials(c);
    if(accepted)ble_transaction=challenge;
    mbedtls_platform_zeroize(plain,sizeof(plain));mbedtls_platform_zeroize(&c,sizeof(c));
    return accepted;
}
