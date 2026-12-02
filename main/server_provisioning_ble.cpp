#include "server_provisioning.h"
#include "sdkconfig.h"
#if CONFIG_VOICE_WIFI_TRANSPORT
#include "voice_wifi.h"
#endif

#if CONFIG_BT_NIMBLE_ENABLED
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "app_config.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "host/ble_hs.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"
#include <atomic>
#include <cstring>

extern std::string voice_server_local_read();
extern bool voice_server_local_write(const std::string&);
extern bool voice_server_take_local_request();
extern void voice_server_local_new_window();
extern void voice_server_local_new_link();

namespace {
constexpr char tag[]="VOICE_BLE";
const ble_uuid128_t service_id=BLE_UUID128_INIT(0xf0,0x63,0x11,0x95,0x88,0x11,0x9d,0x86,0xd4,0x4d,0x8e,0x62,0x01,0x64,0xf8,0x82);
const ble_uuid128_t config_id=BLE_UUID128_INIT(0xf0,0x63,0x11,0x95,0x88,0x11,0x9d,0x86,0xd4,0x4d,0x8e,0x62,0x02,0x64,0xf8,0x82);
std::atomic<bool> synced{false}, open{false};
#if CONFIG_VOICE_WIFI_TRANSPORT
const ble_uuid128_t wifi_id=BLE_UUID128_INIT(0xf0,0x63,0x11,0x95,0x88,0x11,0x9d,0x86,0xd4,0x4d,0x8e,0x62,0x03,0x64,0xf8,0x82);
const ble_uuid128_t wifi_session_id=BLE_UUID128_INIT(0xf0,0x63,0x11,0x95,0x88,0x11,0x9d,0x86,0xd4,0x4d,0x8e,0x62,0x04,0x64,0xf8,0x82);
std::atomic<bool> wifi_open{false}, wifi_advertised{false}, wifi_link{false};
#endif
std::atomic<uint16_t> gatt_link{BLE_HS_CONN_HANDLE_NONE};
uint8_t address_type=0;
bool initialized=false;
uint64_t closes_at=0, next_auto=0;
constexpr uint64_t minute=60000000;
ble_gatt_chr_def chars[4]{};
ble_gatt_svc_def services[2]{};

int access(uint16_t conn, uint16_t, ble_gatt_access_ctxt* context, void* scope) {
#if CONFIG_VOICE_WIFI_TRANSPORT
    if(scope){
        const bool session=scope==&chars[2];
        if(!wifi_open.load()||!wifi_link.load()||gatt_link.load()!=conn)return BLE_ATT_ERR_INSUFFICIENT_AUTHOR;
        if(context->op==BLE_GATT_ACCESS_OP_READ_CHR){
            auto out=session?voice_wifi_ble_session_read():voice_wifi_ble_read();
            return !out.empty()&&os_mbuf_append(context->om,out.data(),out.size())==0?0:BLE_ATT_ERR_UNLIKELY;
        }
        if(context->op==BLE_GATT_ACCESS_OP_WRITE_CHR){
            char text[115];uint16_t len=0;
            if(ble_hs_mbuf_to_flat(context->om,text,sizeof(text),&len)!=0)return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
            const std::string data(text,len);
            return (session?voice_wifi_ble_session_write(data):voice_wifi_ble_write(data))?0:BLE_ATT_ERR_INSUFFICIENT_AUTHOR;
        }
        return BLE_ATT_ERR_UNLIKELY;
    }
    if(wifi_link.load())return BLE_ATT_ERR_INSUFFICIENT_AUTHOR;
#endif
    if(!open.load()||gatt_link.load()!=conn)return BLE_ATT_ERR_INSUFFICIENT_AUTHOR;
    if(context->op==BLE_GATT_ACCESS_OP_READ_CHR){
        const auto text=voice_server_local_read();
        return os_mbuf_append(context->om,text.data(),text.size())==0?0:BLE_ATT_ERR_INSUFFICIENT_RES;
    }
    if(context->op==BLE_GATT_ACCESS_OP_WRITE_CHR){
        char text[158];uint16_t len=0;
        if(ble_hs_mbuf_to_flat(context->om,text,sizeof(text),&len)!=0)return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
        return voice_server_local_write(std::string(text,len))?0:BLE_ATT_ERR_INSUFFICIENT_AUTHOR;
    }
    return BLE_ATT_ERR_UNLIKELY;
}
void advertise();
bool any_window(){
#if CONFIG_VOICE_WIFI_TRANSPORT
    if(wifi_open.load())return true;
#endif
    return open.load();
}
int gap(ble_gap_event* event,void*){
    if(event->type==BLE_GAP_EVENT_CONNECT){
        if(event->connect.status!=0){if(any_window())advertise();}
#if CONFIG_VOICE_WIFI_TRANSPORT
        else if(wifi_advertised.load()){
            if(wifi_open.load()){voice_wifi_ble_new_link();wifi_link.store(true);gatt_link.store(event->connect.conn_handle);}
            else ble_gap_terminate(event->connect.conn_handle,BLE_ERR_REM_USER_CONN_TERM);
        }
#endif
        else if(open.load()){voice_server_local_new_link();gatt_link.store(event->connect.conn_handle);}
        else ble_gap_terminate(event->connect.conn_handle,BLE_ERR_REM_USER_CONN_TERM);
    } else if(event->type==BLE_GAP_EVENT_DISCONNECT){
        gatt_link.store(BLE_HS_CONN_HANDLE_NONE);
#if CONFIG_VOICE_WIFI_TRANSPORT
        if(wifi_link.load())voice_wifi_ble_new_link();
        wifi_link.store(false);
#endif
        if(any_window())advertise();
    }
    return 0;
}
void advertise(){
    if(!any_window()||!synced.load()||ble_gap_adv_active()||gatt_link.load()!=BLE_HS_CONN_HANDLE_NONE)return;
    ble_hs_adv_fields fields{};
    fields.flags=BLE_HS_ADV_F_DISC_GEN|BLE_HS_ADV_F_BREDR_UNSUP;
    fields.uuids128=&service_id;fields.num_uuids128=1;fields.uuids128_is_complete=1;
    int rc=ble_gap_adv_set_fields(&fields);
    const std::string device=app_config_get()->device_id;
    const char* prefix="VI-";
#if CONFIG_VOICE_WIFI_TRANSPORT
    const bool wifi=wifi_open.load();wifi_advertised.store(wifi);if(wifi)prefix="VIW-";
#endif
    const std::string label=prefix+device.substr(device.size()>6?device.size()-6:0);
    ble_hs_adv_fields response{};
    response.name=reinterpret_cast<const uint8_t*>(label.data());response.name_len=label.size();response.name_is_complete=1;
    if(rc==0)rc=ble_gap_adv_rsp_set_fields(&response);
    ble_gap_adv_params params{};params.conn_mode=BLE_GAP_CONN_MODE_UND;params.disc_mode=BLE_GAP_DISC_MODE_GEN;
    if(rc==0)rc=ble_gap_adv_start(address_type,nullptr,BLE_HS_FOREVER,&params,gap,nullptr);
    if(rc!=0&&rc!=BLE_HS_EALREADY)ESP_LOGW(tag,"Advertising start failed: %d",rc);
}
void sync(){if(ble_hs_id_infer_auto(0,&address_type)==0){synced.store(true);advertise();}}
void reset(int){
    synced.store(false);gatt_link.store(BLE_HS_CONN_HANDLE_NONE);
#if CONFIG_VOICE_WIFI_TRANSPORT
    wifi_link.store(false);
#endif
}
void host(void*) {nimble_port_run();nimble_port_freertos_deinit();}
bool start_host(){
    if(initialized)return true;
    if(nimble_port_init()!=ESP_OK)return false;
    chars[0].uuid=&config_id.u;chars[0].access_cb=access;chars[0].flags=BLE_GATT_CHR_F_READ|BLE_GATT_CHR_F_WRITE;
#if CONFIG_VOICE_WIFI_TRANSPORT
    chars[1].uuid=&wifi_id.u;chars[1].access_cb=access;chars[1].arg=&chars[1];chars[1].flags=BLE_GATT_CHR_F_READ|BLE_GATT_CHR_F_WRITE;
    chars[2].uuid=&wifi_session_id.u;chars[2].access_cb=access;chars[2].arg=&chars[2];chars[2].flags=BLE_GATT_CHR_F_READ|BLE_GATT_CHR_F_WRITE;
#endif
    services[0].type=BLE_GATT_SVC_TYPE_PRIMARY;services[0].uuid=&service_id.u;services[0].characteristics=chars;
    ble_svc_gap_init();
    ble_svc_gatt_init();
    ble_svc_gap_device_name_set("Voice Intercom");
    if(ble_gatts_count_cfg(services)!=0||ble_gatts_add_svcs(services)!=0){nimble_port_deinit();return false;}
    ble_hs_cfg.sync_cb=sync;ble_hs_cfg.reset_cb=reset;
    ble_att_set_preferred_mtu(185);
    nimble_port_freertos_init(host);
    initialized=true;return true;
}
void close(){
    open.store(false);
#if CONFIG_VOICE_WIFI_TRANSPORT
    if(wifi_link.load()||(wifi_open.load()&&wifi_advertised.load()))return;
#endif
    ble_gap_adv_stop();
    const auto conn=gatt_link.exchange(BLE_HS_CONN_HANDLE_NONE);
    if(conn!=BLE_HS_CONN_HANDLE_NONE)ble_gap_terminate(conn,BLE_ERR_REM_USER_CONN_TERM);
    ESP_LOGI(tag,"Configuration window closed");
}
}
#if CONFIG_VOICE_WIFI_TRANSPORT
void voice_wifi_ble_window(bool enable){
    wifi_open.store(enable);
    if(!initialized||!synced.load())return;
    if(!enable&&wifi_link.load()){
        const auto conn=gatt_link.load();if(conn!=BLE_HS_CONN_HANDLE_NONE)ble_gap_terminate(conn,BLE_ERR_REM_USER_CONN_TERM);
    }else if(gatt_link.load()==BLE_HS_CONN_HANDLE_NONE){
        ble_gap_adv_stop();advertise();
    }
    ESP_LOGI(tag,"Wi-Fi setup BLE window %s",enable?"open":"closed");
}
#endif
void voice_server_ble_finish(){
    if(!open.load())return;
    // Give a connected App time to read the outcome before disconnecting GATT.
    closes_at=esp_timer_get_time()+4000000;
    next_auto=0;
}
void voice_server_ble_prepare(){
#if !CONFIG_VOICE_WIFI_TRANSPORT
    if(!voice_server_local_available())return;
#endif
    // The BLE controller needs contiguous internal RAM. Reserve its working
    // memory at boot before USB and the audio tasks start allocating.
    if(!start_host())ESP_LOGE(tag,"Unable to prepare configuration service (internal largest block: %u bytes)",
                              unsigned(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL|MALLOC_CAP_8BIT)));
}
void voice_server_ble_tick(bool automatic){
    if(!initialized)return;
    const uint64_t now=esp_timer_get_time();
    if(open.load()&&now>=closes_at)close();
    const bool requested=voice_server_take_local_request();
    if(open.load()){advertise();return;}
    if(!requested&&(!automatic||now<next_auto))return;
    voice_server_local_new_window();
    closes_at=now+5*minute;next_auto=now+30*minute;
    open.store(true);advertise();
    ESP_LOGI(tag,"Configuration window open for five minutes");
}
#else
void voice_server_ble_prepare(){}
void voice_server_ble_tick(bool){}
void voice_server_ble_finish(){}
#if CONFIG_VOICE_WIFI_TRANSPORT
void voice_wifi_ble_window(bool){}
#endif
#endif
