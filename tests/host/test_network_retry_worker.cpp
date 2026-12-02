#include "server_switch_policy.h"
#include <atomic>
#include <cassert>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#define ESP_LOGW(...) ((void)0)
#define pdMS_TO_TICKS(ms) (ms)
static const char* TAG = "test";
static uint64_t now_ms, finish_at, call_busy_until;
static unsigned cellular_checks, broker_failures, signal_ready, saves;
static uint64_t ble_first;
static bool managed, forget_candidate;
static std::string offered_candidate;
static std::atomic<bool> bearer_ready, managed_ready;
struct Probe { uint64_t at; std::string host; };
static std::vector<Probe> attempts;
static std::vector<std::string> results;
struct Stop {};
void vTaskDelay(uint64_t ms) { now_ms+=ms; if(now_ms>finish_at)throw Stop{}; }
int64_t esp_timer_get_time() { return now_ms*1000; }
unsigned esp_random() { return 0; }
enum { CALL_STATE_IDLE=0, CALL_STATE_BUSY=1 };
int webrtc_get_call_state(){return now_ms<call_busy_until?CALL_STATE_BUSY:CALL_STATE_IDLE;}
bool ota_is_in_progress(){return false;}
enum class NetworkStatus { Ready, NotReady };
struct Modem {
    NetworkStatus WaitForNetworkReady(int){return ++cellular_checks==1?NetworkStatus::NotReady:NetworkStatus::Ready;}
} test_modem;
Modem* modem=&test_modem;
struct Mqtt {
    bool connected=false;
    bool IsConnected()const{return connected;}
    bool Subscribe(const std::string&,int){return connected;}
} mqtt;
Mqtt* GetMqttInstance(){return &mqtt;}
bool connect_mqtt(const std::string& host,bool){
    attempts.push_back({now_ms,host});
    return mqtt.connected=attempts.size()>broker_failures;
}
struct app_config_t { const char* base_topic="/voice/test"; const char* device_id="test"; };
const app_config_t* app_config_get(){static app_config_t config;return &config;}
struct VoiceServerRecord { char active[64]; char previous[64]; };
VoiceServerRecord voice_server_records(){return {"active.example.test","previous.example.test"};}
bool voice_server_managed(){return managed;}
void voice_server_ble_tick(bool enable){if(enable&&!ble_first)ble_first=now_ms;}
void voice_server_ble_finish(){}
std::string voice_server_take_candidate(){return std::exchange(offered_candidate,{});}
bool voice_server_save(const std::string&){++saves;return true;}
bool voice_server_verify(const Mqtt&,const std::string& host){return !(forget_candidate&&host=="candidate.example.test");}
void voice_server_status(const char* state){results.emplace_back(state);}
void voice_server_publish_result(Mqtt&){}
void mqtt_sig_transport_ready(){++signal_ready;}

#include "mqtt_reconnect_worker_under_test.inc"

static void reset(bool platform,uint64_t end){
    now_ms=call_busy_until=ble_first=0;finish_at=end;managed=platform;
    bearer_ready=true;managed_ready=false;mqtt.connected=false;forget_candidate=false;
    broker_failures=cellular_checks=signal_ready=saves=0;
    attempts.clear();results.clear();offered_candidate.clear();
}
static void run(){try{reconnect_worker(nullptr);}catch(const Stop&){} }

int main(){
    reset(false,120000);broker_failures=4;call_busy_until=4000;run();
    const uint64_t legacy_attempt_times[]={4000,9000,19000,39000,79000};
    assert(attempts.size()==5 && mqtt.IsConnected() && cellular_checks==0);
    for(size_t i=0;i<attempts.size();++i)assert(attempts[i].at==legacy_attempt_times[i]);

    reset(true,30000);forget_candidate=true;offered_candidate="candidate.example.test";run();
    assert(attempts.size()==4 && attempts[0].at==1000 && attempts[3].at==17000);
    for(size_t i=0;i<3;++i)assert(attempts[i].host=="candidate.example.test");
    assert(attempts.back().host=="active.example.test" && saves==0 && signal_ready==1);
    assert((results==std::vector<std::string>{"rollback","restored"}));

    reset(true,2400000);broker_failures=12;run();
    assert(attempts.size()==13 && signal_ready==1 && managed_ready);
    assert(ble_first==attempts[9].at+1000 && attempts[10].at>=ble_first);
    assert(attempts.back().at-attempts[11].at==300000);
    for(size_t i=0;i<attempts.size();++i)assert(attempts[i].host==(i%2?"previous.example.test":"active.example.test"));

    reset(true,80000);bearer_ready=false;run();
    assert(cellular_checks==2 && attempts.size()==1 && attempts[0].at==62000 && signal_ready==1);
}
