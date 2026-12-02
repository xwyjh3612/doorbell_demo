#include "server_provisioning.h"
#include "sdkconfig.h"
#include "app_config.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "nvs.h"
#include "mbedtls/md.h"
#include "mbedtls/gcm.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <atomic>
#include <cstring>
#include <mutex>

namespace {
const char* ns="voice_srv";
uint8_t key[32]{};
uint8_t ble_key[32]{};
std::atomic<bool> provisioned{false}, local_requested{false};
bool ble_key_ready=false;
std::mutex guard;
VoiceServerRecord records{};
std::string candidate, expected_reply, local_nonce, local_transaction;
std::string result="ready";
uint64_t remote_pending=0, remote_active=0, remote_seen=0;
std::string remote_result;
bool proof_received=false;
std::string hex(const uint8_t* data,size_t len) {
    const char table[]="0123456789abcdef";
    std::string out(len*2,'0');
    for(size_t i=0;i<len;++i){out[i*2]=table[data[i]>>4];out[i*2+1]=table[data[i]&15];}
    return out;
}
std::string nonce() {uint8_t bytes[16];esp_fill_random(bytes,sizeof(bytes));return hex(bytes,sizeof(bytes));}
std::string proof(const std::string& text,const uint8_t* secret=key) {
    uint8_t digest[32]{};
    if(mbedtls_md_hmac(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256),secret,sizeof(key),
                      reinterpret_cast<const unsigned char*>(text.data()),text.size(),digest)!=0)return {};
    return hex(digest,sizeof(digest));
}
bool unhex(const std::string& text,uint8_t* data,size_t length){
    if(text.size()!=2*length)return false;
    auto digit=[](char c){return c>='0'&&c<='9'?c-'0':c>='a'&&c<='f'?c-'a'+10:-1;};
    for(size_t i=0;i<length;++i){int hi=digit(text[2*i]),lo=digit(text[2*i+1]);if(hi<0||lo<0)return false;data[i]=hi*16+lo;}
    return true;
}
bool matches(const std::string& a,const std::string& b) {
    if(a.empty()||a.size()!=b.size())return false;
    unsigned difference=0;
    for(size_t i=0;i<a.size();++i)difference|=static_cast<unsigned char>(a[i]^b[i]);
    return difference==0;
}
bool valid_host(const std::string& host) {
    if(host.empty()||host.size()>=sizeof(records.active)||host.find('.')==std::string::npos)return false;
    bool label_start=true, has_letter=false;
    char last=0;
    for(char c:host){
        if(c=='.') {if(label_start||last=='-')return false;label_start=true;}
        else if((c>='a'&&c<='z')||(c>='0'&&c<='9')||(!label_start&&c=='-')){label_start=false;has_letter|=c>='a'&&c<='z';}
        else return false;
        last=c;
    }
    return has_letter&&!label_start&&last!='-';
}
std::string bind(const std::string& host,const std::string& n) {return std::string(app_config_get()->device_id)+"|"+host+"|"+n;}
std::string topic(const char* suffix) {const auto* cfg=app_config_get();return std::string(cfg->base_topic)+"/"+cfg->device_id+suffix;}
}
void voice_server_setup() {
    nvs_handle_t nvs;
    if(nvs_open(ns,NVS_READONLY,&nvs)!=ESP_OK)return;
    size_t size=sizeof(key);
    if(nvs_get_blob(nvs,"key",key,&size)==ESP_OK&&size==sizeof(key)) {
        size=sizeof(records);
        if(nvs_get_blob(nvs,"hosts",&records,&size)!=ESP_OK||size!=sizeof(records)||
            !memchr(records.active,0,sizeof(records.active))||!valid_host(records.active)||
            !memchr(records.previous,0,sizeof(records.previous))||(*records.previous&&!valid_host(records.previous)))records={};
        if(!*records.active)strlcpy(records.active,app_config_get()->mqtt_host,sizeof(records.active));
        size=sizeof(ble_key);
        ble_key_ready=nvs_get_blob(nvs,"ble_key",ble_key,&size)==ESP_OK&&size==sizeof(ble_key);
        nvs_get_u64(nvs,"remote_seq",&remote_seen);
        provisioned.store(true);
    }
    nvs_close(nvs);
}
bool voice_server_managed(){return provisioned.load();}
VoiceServerRecord voice_server_records(){std::lock_guard<std::mutex> lock(guard);return records;}
bool voice_server_save(const std::string& host) {
    if(!valid_host(host))return false;
    std::lock_guard<std::mutex> lock(guard);
    if(host==records.active)return true;
    VoiceServerRecord next{};
    strlcpy(next.active,host.c_str(),sizeof(next.active));
    strlcpy(next.previous,records.active,sizeof(next.previous));
    nvs_handle_t nvs;
    if(nvs_open(ns,NVS_READWRITE,&nvs)!=ESP_OK)return false;
    bool ok=nvs_set_blob(nvs,"hosts",&next,sizeof(next))==ESP_OK&&nvs_commit(nvs)==ESP_OK;
    nvs_close(nvs);
    if(ok)records=next;
    return ok;
}
std::string voice_server_take_candidate(){
    std::lock_guard<std::mutex> lock(guard);std::string next;next.swap(candidate);
    if(remote_pending){
        remote_active=remote_pending;remote_pending=0;remote_result.clear();
        nvs_handle_t nvs;
        bool stored=false;
        if(nvs_open(ns,NVS_READWRITE,&nvs)==ESP_OK){
            stored=nvs_set_u64(nvs,"remote_seq",remote_active)==ESP_OK&&nvs_commit(nvs)==ESP_OK;
            nvs_close(nvs);
        }
        if(!stored){remote_result=result="storage_error";return {};}
        remote_seen=remote_active;
    }
    return next;
}
void voice_server_status(const char* status){
    std::lock_guard<std::mutex> lock(guard);result=status;
    if(remote_active&&(remote_result.empty()||(remote_result=="rollback"&&result=="restored")))remote_result=result;
}
void voice_server_publish_result(Mqtt& mqtt){
    std::string status;
    uint64_t seq;
    {std::lock_guard<std::mutex> lock(guard);seq=remote_active;status=remote_result;}
    if(!seq||status.empty())return;
    auto serial=std::to_string(seq);
    auto signature=proof("status|"+std::string(app_config_get()->device_id)+"|"+serial+"|"+status);
    if(!signature.empty()&&mqtt.Publish(topic("/manage/up"),"status|"+serial+"|"+status+"|"+signature,1)){
        std::lock_guard<std::mutex> lock(guard);
        if(remote_active==seq){remote_active=0;remote_result.clear();}
    }
}
bool voice_server_management_message(const std::string& name,const std::string& payload) {
    if(name!=topic("/manage/down"))return false;
    if(!voice_server_managed()||payload.size()>153)return true;
    std::lock_guard<std::mutex> lock(guard);
    if(matches(expected_reply,payload))proof_received=true;
    if(payload.compare(0,4,"set|")==0&&candidate.empty()&&result!="checking"&&result!="rollback"&&!remote_active){
        const auto a=payload.find('|',4);
        const auto b=a==std::string::npos?a:payload.find('|',a+1);
        if(b==std::string::npos)return true;
        const auto host=payload.substr(4,a-4), serial=payload.substr(a+1,b-a-1);
        if(!valid_host(host)||serial.empty()||serial.size()>17||serial.find_first_not_of("0123456789")!=std::string::npos)return true;
        uint64_t seq=0;for(char c:serial)seq=seq*10+(c-'0');
        if(seq>remote_seen&&matches(proof("set|"+bind(host,serial)),payload.substr(b+1))){
            remote_pending=seq;local_transaction.clear();candidate=host;result="checking";
        }
    }
    return true;
}
bool voice_server_verify(Mqtt& mqtt,const std::string& host){
    const auto n=nonce(), binding=bind(host,n);
    const auto request=proof("request|"+binding), reply=proof("reply|"+binding);
    if(request.empty()||reply.empty())return false;
    {
        std::lock_guard<std::mutex> lock(guard);
        proof_received=false;
        expected_reply=n+"|"+reply;
    }
    bool verified=false;
    if(mqtt.Publish(topic("/manage/up"),host+"|"+n+"|"+request,1)){
        for(unsigned i=0;i<50&&mqtt.IsConnected();++i){
            {std::lock_guard<std::mutex> lock(guard);if(proof_received){verified=true;break;}}
            vTaskDelay(pdMS_TO_TICKS(100));
        }
    }
    std::lock_guard<std::mutex> lock(guard);
    expected_reply.clear();
    return verified;
}
extern "C" bool voice_server_local_available(void){
#if CONFIG_BT_NIMBLE_ENABLED
    return voice_server_managed()&&ble_key_ready;
#else
    return false;
#endif
}
extern "C" void voice_server_request_local(void){if(voice_server_local_available())local_requested.store(true);}

// GATT calls these only while an authenticated configuration window is open.
std::string voice_server_local_read() {
    std::lock_guard<std::mutex> lock(guard);
    if(local_nonce.empty())local_nonce=nonce();
    const auto identity=std::string(app_config_get()->device_id)+"|"+local_nonce+"|"+local_transaction;
    auto signature=proof("local|"+result+"|"+identity,ble_key);
    if(signature.empty())return {};
    return result+"|"+identity+"|"+signature;
}
bool voice_server_local_write(const std::string& input) {
    if(input.size()<34||input.size()>158||input.size()%2)return false;
    std::lock_guard<std::mutex> lock(guard);
    if(!ble_key_ready||local_nonce.empty()||!candidate.empty()||result=="checking"||result=="rollback"||(remote_active&&remote_result.empty()))return false;
    const auto challenge=std::move(local_nonce);local_nonce.clear();
    uint8_t iv[12],wire[79],plain[64];
    const auto length=input.size()/2-16;
    if(!unhex(challenge.substr(0,24),iv,sizeof(iv))||!unhex(input,wire,length+16))return false;
    const std::string aad="configure|"+std::string(app_config_get()->device_id)+"|"+challenge;
    mbedtls_gcm_context gcm;
    mbedtls_gcm_init(&gcm);
    int rc=mbedtls_gcm_setkey(&gcm,MBEDTLS_CIPHER_ID_AES,ble_key,256);
    if(rc==0)rc=mbedtls_gcm_auth_decrypt(&gcm,length,iv,sizeof(iv),reinterpret_cast<const uint8_t*>(aad.data()),aad.size(),wire+length,16,wire,plain);
    mbedtls_gcm_free(&gcm);
    if(rc!=0)return false;
    std::string host(reinterpret_cast<const char*>(plain),length);
    if(!valid_host(host))return false;
    local_transaction=challenge;candidate=host;result="checking";
    return true;
}
void voice_server_local_new_window() {
    std::lock_guard<std::mutex> lock(guard);
    local_nonce.clear();
    // Keep the signed result while this transaction can be read after a reconnect.
    if(local_transaction.empty()&&result!="checking"&&result!="rollback")result="ready";
}
bool voice_server_take_local_request(){return local_requested.exchange(false);}
void voice_server_local_new_link(){std::lock_guard<std::mutex> lock(guard);local_nonce.clear();}
