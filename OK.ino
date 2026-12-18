#include <Arduino.h>
#include <WiFi.h>
#include <Preferences.h>
#include <WebServer.h>
#include <SPI.h>
#include <SD.h>
#include <TFT_eSPI.h>
#include <esp_wifi.h>
#include <esp_netif.h>

#include <Wire.h>
#include <RTClib.h>
#include <time.h>
#include <sys/time.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/queue.h>
#include <freertos/semphr.h>
#include "AudioFileSourceSD.h"
#include "AudioGeneratorMP3.h"
#include "AudioOutputI2S.h"

// Forward declaration required by Arduino IDE auto-generated prototypes.
struct AlarmItem;
struct AudioCommand;

// ============================================================
// TFT
// ============================================================

#define TFT_ROTATION 1
#define TFT_BL_PIN 2
#define TFT_DEFAULT_BRIGHTNESS 180
#define TFT_DEFAULT_TIMEOUT_MIN 5

TFT_eSPI tft = TFT_eSPI();
Preferences displayPrefs;
uint8_t displayBrightness=TFT_DEFAULT_BRIGHTNESS;
bool displayAlwaysOn=false, displayIsAwake=true, displayNeedsRedraw=false;
uint16_t displayTimeoutMinutes=TFT_DEFAULT_TIMEOUT_MIN;
uint8_t tftBackGesture=0; // 0=triple click, 1=long press
uint32_t displayLastActivityMs=0;
volatile bool displayWebUpdatePending=false;
SemaphoreHandle_t displaySettingsMutex=nullptr;
void applyTftBrightness(uint8_t v){displayBrightness=constrain(v,5,255);analogWrite(TFT_BL_PIN,displayIsAwake?displayBrightness:0);}
void wakeTftDisplay(){displayLastActivityMs=millis();if(!displayIsAwake){displayIsAwake=true;tft.writecommand(TFT_DISPON);applyTftBrightness(displayBrightness);displayNeedsRedraw=true;}}
void serviceTftPower(){if(displayAlwaysOn||!displayTimeoutMinutes||!displayIsAwake)return;if((uint32_t)(millis()-displayLastActivityMs)>=(uint32_t)displayTimeoutMinutes*60000UL){displayIsAwake=false;analogWrite(TFT_BL_PIN,0);tft.writecommand(TFT_DISPOFF);}}
void loadDisplaySettings(){if(!displayPrefs.begin("padhdisp",true))return;displayBrightness=constrain(displayPrefs.getUChar("bright",TFT_DEFAULT_BRIGHTNESS),5,255);displayAlwaysOn=displayPrefs.getBool("always",false);displayTimeoutMinutes=constrain(displayPrefs.getUShort("timeout",TFT_DEFAULT_TIMEOUT_MIN),1,120);tftBackGesture=constrain(displayPrefs.getUChar("back",0),0,1);displayPrefs.end();}
bool saveDisplaySettings(){if(displaySettingsMutex)xSemaphoreTake(displaySettingsMutex,portMAX_DELAY);if(!displayPrefs.begin("padhdisp",false)){if(displaySettingsMutex)xSemaphoreGive(displaySettingsMutex);return false;}displayPrefs.putUChar("bright",displayBrightness);displayPrefs.putBool("always",displayAlwaysOn);displayPrefs.putUShort("timeout",displayTimeoutMinutes);displayPrefs.putUChar("back",tftBackGesture);displayPrefs.end();if(displaySettingsMutex)xSemaphoreGive(displaySettingsMutex);return true;}

// ============================================================
// WIFI ACCESS POINT
// ============================================================

String wifiSsid="ESP32-IMAGE-TEST",wifiPassword="12345678";
const char* AP_SSID="ESP32-IMAGE-TEST";
const char* AP_PASS="12345678";

WebServer webServer(80);

// ==================== NETWORK SECURITY ====================
Preferences securityPrefs;
String adminMacs[12],whiteMacs[24],blackMacs[24];uint8_t adminCount=0,whiteCount=0,blackCount=0;
String adminPassword="0000",adminSessionToken;bool whiteFilterEnabled=false,blackFilterEnabled=false;
uint32_t adminSessionUntil=0,wifiRestartAt=0;bool wifiRestartPending=false;
struct PendingApStation{uint8_t mac[6];uint8_t aid;};QueueHandle_t apStationQueue=nullptr;
String normMac(String m){m.trim();m.toUpperCase();m.replace("-",":");if(m.length()!=17)return "";for(int i=0;i<17;i++){if(i%3==2){if(m[i]!=':')return "";}else if(!isxdigit((unsigned char)m[i]))return "";}return m;}
String macText(const uint8_t*m){char b[18];snprintf(b,sizeof(b),"%02X:%02X:%02X:%02X:%02X:%02X",m[0],m[1],m[2],m[3],m[4],m[5]);return String(b);}
bool hasMac(String m,String*a,uint8_t n){for(int i=0;i<n;i++)if(a[i]==m)return true;return false;}
bool isAdmin(String m){return hasMac(m,adminMacs,adminCount);}
void removeMac(String m,String*a,uint8_t&n){for(int i=0;i<n;)if(a[i]==m){for(int j=i;j<n-1;j++)a[j]=a[j+1];a[--n]="";}else i++;}
void parseMacs(String raw,String*a,uint8_t&n,uint8_t max){n=0;while(raw.length()&&n<max){int p=raw.indexOf(',');String m=normMac(p<0?raw:raw.substring(0,p));if(p<0)raw="";else raw.remove(0,p+1);if(m.length()&&!hasMac(m,a,n))a[n++]=m;}}
bool saveSec(){if(!securityPrefs.begin("padhsec",false))return false;String a,w,b;for(int i=0;i<adminCount;i++){if(i)a+=",";a+=adminMacs[i];}for(int i=0;i<whiteCount;i++){if(i)w+=",";w+=whiteMacs[i];}for(int i=0;i<blackCount;i++){if(i)b+=",";b+=blackMacs[i];}securityPrefs.putString("admins",a);securityPrefs.putString("white",w);securityPrefs.putString("black",b);securityPrefs.putString("adminpw",adminPassword);securityPrefs.putBool("whiteOn",whiteFilterEnabled);securityPrefs.putBool("blackOn",blackFilterEnabled);securityPrefs.putString("ssid",wifiSsid);securityPrefs.putString("wifipw",wifiPassword);securityPrefs.end();return true;}
void loadSec(){if(!securityPrefs.begin("padhsec",true))return;parseMacs(securityPrefs.getString("admins",""),adminMacs,adminCount,12);parseMacs(securityPrefs.getString("white",""),whiteMacs,whiteCount,24);parseMacs(securityPrefs.getString("black",""),blackMacs,blackCount,24);adminPassword=securityPrefs.getString("adminpw","0000");whiteFilterEnabled=securityPrefs.getBool("whiteOn",false);blackFilterEnabled=securityPrefs.getBool("blackOn",false);wifiSsid=securityPrefs.getString("ssid",wifiSsid);wifiPassword=securityPrefs.getString("wifipw",wifiPassword);securityPrefs.end();if(whiteFilterEnabled&&blackFilterEnabled)blackFilterEnabled=false;for(int i=0;i<adminCount;i++){removeMac(adminMacs[i],whiteMacs,whiteCount);removeMac(adminMacs[i],blackMacs,blackCount);}}
bool adminOK(){return webServer.hasHeader("X-Admin-Token")&&webServer.header("X-Admin-Token")==adminSessionToken&&adminSessionToken.length()&&(int32_t)(adminSessionUntil-millis())>0;}
bool needAdmin(){if(adminOK()){adminSessionUntil=millis()+1800000UL;return true;}webServer.send(401,"application/json","{\"ok\":false,\"error\":\"admin_required\"}");return false;}
void secLog(const char*e,String d=""){Serial.printf("[SECURITY] %s %s\n",e,d.c_str());}
void secLogin(){String m=normMac(webServer.arg("mac")),p=webServer.arg("password");if(!isAdmin(m)||p!=adminPassword){secLog("LOGIN_FAILED",m);webServer.send(403,"application/json","{\"ok\":false}");return;}char t[17];snprintf(t,sizeof(t),"%08lX%08lX",(unsigned long)esp_random(),(unsigned long)esp_random());adminSessionToken=t;adminSessionUntil=millis()+1800000UL;webServer.send(200,"application/json","{\"ok\":true,\"token\":\""+adminSessionToken+"\"}");}
void secEnroll(){String m=normMac(webServer.arg("mac")),p=webServer.arg("password");if(!m.length()||p!=adminPassword){webServer.send(400,"application/json","{\"ok\":false}");return;}if(adminCount){if(!needAdmin())return;if(!isAdmin(m)){if(adminCount>=12){webServer.send(507,"application/json","{}");return;}adminMacs[adminCount++]=m;}}else{adminMacs[adminCount++]=m;secLog("FIRST_ADMIN_ENROLLED",m);}removeMac(m,whiteMacs,whiteCount);removeMac(m,blackMacs,blackCount);saveSec();if(adminCount==1&&adminSessionToken.length()==0)secLogin();else webServer.send(200,"application/json","{\"ok\":true}");}
void secPassword(){if(!needAdmin())return;String a=webServer.arg("current"),b=webServer.arg("next");if(a!=adminPassword||b.length()<4||b.length()>32||b!=webServer.arg("repeat")){webServer.send(400,"application/json","{\"ok\":false}");return;}adminPassword=b;saveSec();secLog("ADMIN_PASSWORD_CHANGED");webServer.send(200,"application/json","{\"ok\":true}");}
void secAdminDelete(){if(!needAdmin())return;String m=normMac(webServer.arg("mac"));if(!isAdmin(m)||adminCount<=1){webServer.send(409,"application/json","{\"ok\":false,\"error\":\"last_admin_protected\"}");return;}removeMac(m,adminMacs,adminCount);saveSec();secLog("ADMIN_REMOVED",m);webServer.send(200,"application/json","{\"ok\":true}");}
void secList(){if(!needAdmin())return;String j="{\"ssid\":\""+wifiSsid+"\",\"admins\":[";for(int i=0;i<adminCount;i++){if(i)j+=",";j+="\""+adminMacs[i]+"\"";}j+="],\"white\":[";for(int i=0;i<whiteCount;i++){if(i)j+=",";j+="\""+whiteMacs[i]+"\"";}j+="],\"black\":[";for(int i=0;i<blackCount;i++){if(i)j+=",";j+="\""+blackMacs[i]+"\"";}j+="],\"whiteOn\":"+String(whiteFilterEnabled?"true":"false")+",\"blackOn\":"+String(blackFilterEnabled?"true":"false")+"}";webServer.send(200,"application/json",j);}
void secEnforceConnected(){wifi_sta_list_t st={};if(esp_wifi_ap_get_sta_list(&st)!=ESP_OK)return;for(int i=0;i<st.num;i++){String m=macText(st.sta[i].mac);bool ok=isAdmin(m)||(!whiteFilterEnabled&&!blackFilterEnabled)||(whiteFilterEnabled&&hasMac(m,whiteMacs,whiteCount))||(blackFilterEnabled&&!hasMac(m,blackMacs,blackCount));if(!ok){esp_wifi_deauth_sta(st.sta[i].aid);secLog("CONNECTED_STATION_REMOVED",m);}}}
void secMac(){if(!needAdmin())return;String m=normMac(webServer.arg("mac")),l=webServer.arg("list"),a=webServer.arg("action");if(!m.length()||(l!="white"&&l!="black")||isAdmin(m)){webServer.send(400,"application/json","{\"ok\":false}");return;}String*arr=l=="white"?whiteMacs:blackMacs;uint8_t&n=l=="white"?whiteCount:blackCount;if(a=="remove")removeMac(m,arr,n);else if(a=="add"&&n<24){if(!hasMac(m,arr,n))arr[n++]=m;}else{webServer.send(409,"application/json","{\"ok\":false}");return;}saveSec();secEnforceConnected();webServer.send(200,"application/json","{\"ok\":true}");}
void secFilter(){if(!needAdmin())return;String m=webServer.arg("mode");bool on=webServer.arg("enabled")=="1";if(m=="white"){if(on&&!whiteCount){webServer.send(409,"application/json","{\"ok\":false,\"error\":\"empty_whitelist\"}");return;}whiteFilterEnabled=on;if(on)blackFilterEnabled=false;}else if(m=="black"){blackFilterEnabled=on;if(on)whiteFilterEnabled=false;}else{webServer.send(400,"application/json","{}");return;}saveSec();secEnforceConnected();secLog("FILTER_CHANGED",m+(on?" ON":" OFF"));webServer.send(200,"application/json","{\"ok\":true}");}
void secPublicReset(){if(!needAdmin())return;publicResetRequested=true;tftPublicResetChoice=0;webServer.send(200,"application/json","{\"ok\":true,\"physical_confirmation_required\":true}");secLog("PUBLIC_RESET_REQUESTED");}
void secWifi(){if(!needAdmin())return;String n=webServer.arg("ssid"),p=webServer.arg("password");if(!n.length()||n.length()>32||p.length()<8||p.length()>63){webServer.send(400,"application/json","{\"ok\":false}");return;}wifiSsid=n;wifiPassword=p;saveSec();wifiRestartPending=true;wifiRestartAt=millis()+1300;secLog("WIFI_CHANGED",n);webServer.send(200,"application/json","{\"ok\":true}");}
void secStations(){if(!needAdmin())return;wifi_sta_list_t st={};esp_netif_sta_list_t ipList={};esp_wifi_ap_get_sta_list(&st);esp_netif_get_sta_list(&st,&ipList);String j="{\"stations\":[";for(int i=0;i<st.num;i++){if(i)j+=",";String m=macText(st.sta[i].mac);String ip=(i<ipList.num)?IPAddress(ipList.sta[i].ip.addr).toString():"";j+="{\"mac\":\""+m+"\",\"ip\":\""+ip+"\",\"admin\":"+String(isAdmin(m)?"true":"false")+"}";}j+="]}";webServer.send(200,"application/json",j);}
void secEvent(WiFiEvent_t e,WiFiEventInfo_t i){if(e==ARDUINO_EVENT_WIFI_AP_STACONNECTED&&apStationQueue){PendingApStation p={};memcpy(p.mac,i.wifi_ap_staconnected.mac,6);p.aid=i.wifi_ap_staconnected.aid;xQueueSend(apStationQueue,&p,0);}}
void secProcess(){if(!apStationQueue)return;PendingApStation p;while(xQueueReceive(apStationQueue,&p,0)==pdTRUE){String m=macText(p.mac);bool ok=isAdmin(m)||(!whiteFilterEnabled&&!blackFilterEnabled)||(whiteFilterEnabled&&hasMac(m,whiteMacs,whiteCount))||(blackFilterEnabled&&!hasMac(m,blackMacs,blackCount));if(!ok){esp_wifi_deauth_sta(p.aid);secLog("STATION_BLOCKED",m);}}}
void secWifiRestart(){if(!wifiRestartPending||(int32_t)(millis()-wifiRestartAt)<0)return;wifiRestartPending=false;adminSessionToken="";WiFi.softAPdisconnect(true);vTaskDelay(pdMS_TO_TICKS(300));bool ok=WiFi.softAP(wifiSsid.c_str(),wifiPassword.c_str(),6,false,4);Serial.printf("[WIFI] Restart %s SSID=%s\n",ok?"OK":"FAILED",wifiSsid.c_str());displayWebUpdatePending=true;}


// ============================================================
// SD CARD - existing tested wiring
#define SD_CS    5
#define SD_SCK   18
#define SD_MISO  19
#define SD_MOSI  23

bool sdReady = false;
uint32_t sdTotalMiBCached = 0;
uint32_t sdUsedMiBCached = 0;
String cachedMp3PathsJson = "[]";
File uploadFile;
bool musicUiVisible = false;

void setupStorage()
{
  Serial.println("[SD] Initializing using the proven SPI pinout...");
  SPI.begin(SD_SCK, SD_MISO, SD_MOSI, SD_CS);
  // ابتدا 10MHz و در صورت ناسازگاری کارت/سیم‌کشی، سرعت پیش‌فرض.
  bool sdStarted = SD.begin(SD_CS, SPI, 10000000);
  if (!sdStarted || SD.cardType() == CARD_NONE)
  {
    SD.end();
    sdStarted = SD.begin(SD_CS, SPI);
  }
  if (!sdStarted || SD.cardType() == CARD_NONE)
  {
    sdReady = false;
    Serial.println("[SD] ERROR: SD card unavailable.");
    return;
  }
  sdReady = true;
  sdTotalMiBCached = (uint32_t)(SD.totalBytes() / 1048576ULL);
  sdUsedMiBCached = (uint32_t)(SD.usedBytes() / 1048576ULL);
  Serial.printf("[SD] READY | card: %llu MB | total=%lu MB used=%lu MB\n",
    (unsigned long long)(SD.cardSize() / (1024ULL * 1024ULL)),
    (unsigned long)sdTotalMiBCached,
    (unsigned long)sdUsedMiBCached);
}

// ==================== AUDIO PLAYER SUBSYSTEM ====================



// ============================================================
// ESP32 PADHANIS AUDIO PLAYER
// Pure C++ / Arduino
// ESP8266Audio
// Direct HTTP controls - NO JavaScript required for controls
// ============================================================

// ============================================================
// SD CARD PINS
// ============================================================


// ============================================================
// I2S PINS
// ============================================================

#define I2S_BCLK   26
#define I2S_LRC    25
#define I2S_DOUT   22

// ============================================================
// WIFI ACCESS POINT
// ============================================================

const char* WIFI_SSID = "Padhanis Audio";
const char* WIFI_PASS = "12345678";

// Optional DS3231 RTC: SDA=GPIO21, SCL=GPIO32.
#define RTC_SDA 21
#define RTC_SCL 32
RTC_DS3231 rtc;
bool rtcAvailable = false;
bool clockValid = false;
String webNotice = "";
String lastSchedulerMinute = "";
uint32_t lastAlarmPollMs = 0;


// ============================================================
// AUDIO OBJECTS
// ============================================================

AudioGeneratorMP3* mp3 = nullptr;
AudioFileSourceSD* audioFile = nullptr;
// DSP-capable I2S output: three-band tone control is applied to decoded PCM.
class PadhanisAudioOutputI2SEQ : public AudioOutputI2S {
public:
  float bass = 0.0f, mid = 0.0f, treble = 0.0f; // dB, -12..+12
  float gb=0.0f, gm=0.0f, gt=0.0f;
  bool enabled=true;
  float low[2] = {0,0}, midLow[2] = {0,0};
  float playbackSpeed = 1.0f;
  // Output-frame phase accumulator. Supports both slower (0.5x) and faster
  // playback without changing the I2S clock or allocating in the callback.
  float speedAccumulator = 0.0f;
  void SetPlaybackSpeed(float factor) {
    playbackSpeed = constrain(factor, 0.5f, 2.0f);
    speedAccumulator = 0.0f;
  }
  void SetEQ(float b, float m, float t, bool on=true) { bass=b; mid=m; treble=t; enabled=on; gb=powf(10.0f,b/20.0f)-1.0f; gm=powf(10.0f,m/20.0f)-1.0f; gt=powf(10.0f,t/20.0f)-1.0f; }
  bool ConsumeSample(int16_t sample[2]) override {
    // Number of output frames per decoded input frame: 2 at 0.5x,
    // 1 at 1x, and alternating frame drops at 1.5x / 2x.
    speedAccumulator += 1.0f / playbackSpeed;
    uint8_t outputFrames = (uint8_t)speedAccumulator;
    speedAccumulator -= outputFrames;
    if (outputFrames == 0) return true;

    int16_t processed[2] = {sample[0], sample[1]};
    if (!enabled) { for(uint8_t n=0;n<outputFrames;n++){ int16_t frame[2]={processed[0],processed[1]}; if(!AudioOutputI2S::ConsumeSample(frame)) return false; } return true; }
    const float aLow=0.025f, aMid=0.22f;
    for(int c=0;c<2;c++) {
      float x=(float)processed[c];
      low[c] += aLow*(x-low[c]);
      midLow[c] += aMid*(x-midLow[c]);
      float lo=low[c], md=midLow[c]-low[c], hi=x-midLow[c];
      float y=x + gb*lo + gm*md + gt*hi;
      if(y>32767)y=32767; if(y<-32768)y=-32768;
      processed[c]=(int16_t)y;
    }
    for(uint8_t n=0;n<outputFrames;n++) {
      int16_t frame[2] = {processed[0], processed[1]};
      if(!AudioOutputI2S::ConsumeSample(frame)) return false;
    }
    return true;
  }
};
PadhanisAudioOutputI2SEQ* audioOutput = nullptr;
float eqBass=0.0f, eqMid=0.0f, eqTreble=0.0f;
bool eqEnabled=true;
float requestedBass=0, requestedMid=0, requestedTreble=0;
volatile bool eqChangePending=false;
uint32_t trackStartedMs=0, seekBaseMs=0, trackDurationMs=0;
uint32_t requestedSeekByte=0;
// One automatic recovery attempt per explicitly started track.
bool audioRecoveryUsed = false;
bool audioRecoveryStartInProgress = false;
// Optional analog joystick defaults; change these pins to match the wiring.
#define JOY_X_PIN 34
#define JOY_Y_PIN 35
#define JOY_SW_PIN 4
#define JOY_ENABLED 1
// Joystick calibration and hysteresis. The stick must move clearly away from
// center before an action is triggered, and return near center before re-arming.
int joyCenterX=2048, joyCenterY=2048;
const int JOY_ACTIVATE_DELTA_X = 1100; // آستانه فعال‌سازی محور X
const int JOY_ACTIVATE_DELTA_Y = 1100; // آستانه فعال‌سازی محور Y
const int JOY_RELEASE_DELTA_X  = 520;  // محدوده رهاسازی محور X
const int JOY_RELEASE_DELTA_Y  = 520;  // محدوده رهاسازی محور Y
const uint32_t JOY_SAMPLE_INTERVAL_MS = 25;
const uint32_t JOY_NEUTRAL_STABLE_MS = 250;
const uint32_t JOY_DIRECTION_STABLE_MS = 100;
uint32_t joyLastActionMs=0, joyLastPressMs=0;
uint32_t joyNeutralSinceMs=0, joyCandidateSinceMs=0;
// Volume starts changing only after a deliberate 1-second hold.
uint32_t joyVolumeHoldSinceMs=0, joyVolumeRepeatMs=0;
const uint32_t JOY_VOLUME_HOLD_DELAY_MS = 450;
const uint32_t JOY_VOLUME_REPEAT_MS = 100;
const float JOY_VOLUME_STEP = 0.02f; // 2% per repeat = about 20% per second
int joyLastDirection=0, joyCandidateDirection=0;
bool joySwitchWasDown=false;


// ============================================================
// AUDIO SETTINGS
// ============================================================

// 0.25 = 25%
// 1.00 = 100%
// 2.00 = 200%
// حداکثر بهرهٔ خروجی در رابط کاربری 1.20 = 120% است.

float volumeGain = 0.25f;
portMUX_TYPE volumeTargetMux = portMUX_INITIALIZER_UNLOCKED;
float joystickVolumeTarget = 0.25f;
float playbackSpeed = 1.0f;
volatile float requestedPlaybackSpeed = 1.0f;
volatile bool playbackSpeedChangePending = false;
volatile uint8_t manualRelayMask = 0;
volatile uint8_t manualRelayOverrideMask = 0;
volatile uint8_t relayEffectiveMask = 0;

// ============================================================
// PLAYLIST
// ============================================================

#define MAX_PLAYLIST 100

String playlist[MAX_PLAYLIST];
int playlistCount = 0;
int currentIndex = -1;

String currentFolder = "/";
String cachedCurrentFolderListJson = "[]";

// ============================================================
// PLAYER STATE
// ============================================================

bool playing = false;
bool paused = false;
volatile bool uploadActive = false;

String currentTrack = "";

// ============================================================
// PLAY MODES
// ============================================================

enum PlayMode
{
  MODE_ONCE,
  MODE_REPEAT_ONE,
  MODE_REPEAT_ALL,
  MODE_SHUFFLE
};

PlayMode playMode = MODE_ONCE;

// ============================================================
// ALARM SCHEDULER (stored on SD card in /alarms.dat)
// Weekday indexes: Saturday=0 ... Friday=6.
// ============================================================
#define MAX_ALARMS 24
#define ALARM_DATA_PATH "/alarms.dat"
#define ALARM_TEMP_PATH "/alarms.tmp"
#define ALARM_BACKUP_PATH "/alarms.bak"

struct AlarmItem
{
  uint32_t id;
  String name;
  String time;       // HH:MM
  String file;       // absolute path to an MP3 on the SD card
  uint8_t daysMask;  // bit 0=Saturday ... bit 6=Friday
  String date;       // YYYY-MM-DD for one-time alarms, empty for recurring alarms
  uint8_t repeatCount;
  float gain;
  bool enabled;
  String lastFired;  // persisted minute key to avoid duplicate firing after reset
  String endTime;
  uint8_t relayMask;
};

AlarmItem alarms[MAX_ALARMS];
int alarmCount = 0;
uint32_t nextAlarmId = 1;
bool alarmPlaybackActive = false;
String alarmPlaybackPath = "";
uint8_t alarmRepeatsRemaining = 0;
float volumeBeforeAlarm = 0.25f;
uint32_t activeAlarmId = 0;
#define RELAY_SDA_PIN 16
#define RELAY_SCL_PIN 17
#define RELAY_PCF_ADDRESS 0x20
#define RELAY_NAMES_PATH "/relay_names.cfg"
TwoWire RelayWire(1);
String relayNames[8] = {"رله ۱","رله ۲","رله ۳","رله ۴","رله ۵","رله ۶","رله ۷","رله ۸"};
uint8_t lastRelayOutput = 0xFF;
bool relayOutputKnown = false;
SemaphoreHandle_t alarmMutex = nullptr;
TaskHandle_t relayTaskHandle = nullptr;

// فرمان‌های صوتی فقط در task هسته ۱ اجرا می‌شوند.
enum AudioCommandType : uint8_t { AC_PLAY, AC_PAUSE, AC_STOP, AC_NEXT, AC_PREVIOUS, AC_PLAY_INDEX, AC_SEEK, AC_TOGGLE, AC_ALARM, AC_SET_VOLUME, AC_SELECT_INDEX };
struct AudioCommand
{
  AudioCommandType type;
  int32_t value;
  uint32_t bytePosition;
  float gain;
  uint8_t repeats;
  bool acknowledge;
  char path[192];
};
QueueHandle_t audioCommandQueue = nullptr;
SemaphoreHandle_t audioCommandAck = nullptr;
SemaphoreHandle_t sdMutex = nullptr;
TaskHandle_t controlTaskHandle = nullptr;
TaskHandle_t webTaskHandle = nullptr;
TaskHandle_t audioTaskHandle = nullptr;

bool queueAudioCommand(const AudioCommand& command, uint32_t waitMs=0);
bool stopAudioForStorageOperation();
void controlTask(void* parameter);
void webTask(void* parameter);
void audioTask(void* parameter);
void nextTrack();
void previousTrack();
void playCurrent();
void rebuildMp3PathsCache();
void rebuildCurrentFolderListCache();
bool startTrack(String path, uint32_t seekByte = 0);
void stopAudio(bool preserveAlarmState = false);

// ============================================================
// UTILITY
// ============================================================

String getFileName(String path)
{
  int p = path.lastIndexOf('/');

  if (p < 0)
    return path;

  return path.substring(p + 1);
}

// ------------------------------------------------------------

String normalizePath(String path)
{
  path.trim();

  if (path.length() == 0)
    return "/";

  if (!path.startsWith("/"))
    path = "/" + path;

  while (path.length() > 1 && path.endsWith("/"))
  {
    path.remove(path.length() - 1);
  }

  return path;
}

// ------------------------------------------------------------

String getParentPath(String path)
{
  path = normalizePath(path);

  if (path == "/")
    return "/";

  int p = path.lastIndexOf('/');

  if (p <= 0)
    return "/";

  return path.substring(0, p);
}

// ------------------------------------------------------------

bool isMP3(String name)
{
  name.toLowerCase();

  return name.endsWith(".mp3");
}

// Conservative validation for paths received from the browser.
bool safePath(const String& path)
{
  return path.startsWith("/") && path.indexOf("..") < 0 &&
         path.indexOf("//") < 0 && path.indexOf('\\') < 0;
}

String htmlEscape(String s)
{
  s.replace("&", "&amp;");
  s.replace("<", "&lt;");
  s.replace(">", "&gt;");
  s.replace("\"", "&quot;");
  s.replace("'", "&#39;");
  return s;
}

String jsonEscape(String s)
{
  s.replace("\\", "\\\\");
  s.replace("\"", "\\\"");
  s.replace("\r", "\\r");
  s.replace("\n", "\\n");
  s.replace("\t", "\\t");
  return s;
}

String encodeStorageField(const String& input)
{
  const char *hex = "0123456789ABCDEF";
  String out;
  for (size_t i = 0; i < input.length(); ++i)
  {
    uint8_t c = (uint8_t)input[i];
    bool keep = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                (c >= '0' && c <= '9') || c == '/' || c == '_' ||
                c == '-' || c == '.' || c == ':';
    if (keep) out += (char)c;
    else { out += '%'; out += hex[(c >> 4) & 0x0F]; out += hex[c & 0x0F]; }
  }
  return out;
}

int hexValue(char c)
{
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  return -1;
}

String decodeStorageField(const String& input)
{
  String out;
  for (size_t i = 0; i < input.length(); ++i)
  {
    if (input[i] == '%' && i + 2 < input.length())
    {
      int hi = hexValue(input[i + 1]), lo = hexValue(input[i + 2]);
      if (hi >= 0 && lo >= 0) { out += (char)((hi << 4) | lo); i += 2; continue; }
    }
    out += input[i];
  }
  return out;
}

int splitPipeFields(const String& line, String fields[], int maxFields)
{
  int count = 0, start = 0;
  for (int i = 0; i <= (int)line.length(); ++i)
  {
    if (i == (int)line.length() || line[i] == '|')
    {
      if (count < maxFields) fields[count] = line.substring(start, i);
      ++count; start = i + 1;
      if (count >= maxFields && i < (int)line.length()) return count;
    }
  }
  return count;
}

bool isDigitsAt(const String& s, int start, int count)
{
  if (start < 0 || count <= 0 || start + count > (int)s.length()) return false;
  for (int i = start; i < start + count; ++i) if (s[i] < '0' || s[i] > '9') return false;
  return true;
}

bool validTimeString(const String& v)
{
  if (v.length() != 5 || v[2] != ':' || !isDigitsAt(v,0,2) || !isDigitsAt(v,3,2)) return false;
  int h=v.substring(0,2).toInt(), m=v.substring(3,5).toInt();
  return h <= 23 && m <= 59;
}

bool leapYear(int y) { return (y % 4 == 0 && y % 100 != 0) || (y % 400 == 0); }
int daysInMonth(int y, int m)
{
  static const uint8_t ds[] = {31,28,31,30,31,30,31,31,30,31,30,31};
  if (m < 1 || m > 12) return 0;
  if (m == 2 && leapYear(y)) return 29;
  return ds[m-1];
}

bool validDateString(const String& v)
{
  if (v.length()!=10 || v[4]!='-' || v[7]!='-' || !isDigitsAt(v,0,4) || !isDigitsAt(v,5,2) || !isDigitsAt(v,8,2)) return false;
  int y=v.substring(0,4).toInt(), m=v.substring(5,7).toInt(), d=v.substring(8,10).toInt();
  return y>=2024 && y<=2099 && m>=1 && m<=12 && d>=1 && d<=daysInMonth(y,m);
}

bool parseDateTimeInput(const String& v, int& y, int& mo, int& d, int& h, int& mi, int& sec)
{
  // Browser datetime-local format: YYYY-MM-DDTHH:MM[:SS]
  if (v.length()<16 || v[4]!='-' || v[7]!='-' || v[10]!='T' || v[13]!=':' ||
      !isDigitsAt(v,0,4) || !isDigitsAt(v,5,2) || !isDigitsAt(v,8,2) || !isDigitsAt(v,11,2) || !isDigitsAt(v,14,2)) return false;
  y=v.substring(0,4).toInt(); mo=v.substring(5,7).toInt(); d=v.substring(8,10).toInt();
  h=v.substring(11,13).toInt(); mi=v.substring(14,16).toInt(); sec=0;
  if (v.length()>=19 && v[16]==':' && isDigitsAt(v,17,2)) sec=v.substring(17,19).toInt();
  return y>=2024 && y<=2099 && mo>=1 && mo<=12 && d>=1 && d<=daysInMonth(y,mo) && h<=23 && mi<=59 && sec<=59;
}

void setSystemClockFromDateTime(const DateTime& dt)
{
  // Treat the entered wall-clock fields as the device's wall clock (no Internet/NTP required).
  struct timeval tv; tv.tv_sec=(time_t)dt.unixtime(); tv.tv_usec=0;
  settimeofday(&tv, nullptr); clockValid=true; lastSchedulerMinute="";
}

bool getClockFields(struct tm& out)
{
  if (!clockValid) return false;
  time_t now; time(&now);
  if (now < 1704067200) return false;
  return gmtime_r(&now, &out) != nullptr;
}

String dateKey(int y,int m,int d)
{
  char b[11]; snprintf(b,sizeof(b),"%04d-%02d-%02d",y,m,d); return String(b);
}

String clockText()
{
  struct tm t;
  if (!getClockFields(t)) return String("Not set - use the clock form below");
  char b[24]; snprintf(b,sizeof(b),"%04d-%02d-%02d %02d:%02d:%02d",t.tm_year+1900,t.tm_mon+1,t.tm_mday,t.tm_hour,t.tm_min,t.tm_sec);
  return String(b);
}

String currentMinuteKey(struct tm& t)
{
  char b[18]; snprintf(b,sizeof(b),"%04d-%02d-%02dT%02d:%02d",t.tm_year+1900,t.tm_mon+1,t.tm_mday,t.tm_hour,t.tm_min);
  return String(b);
}

bool validAlarmRecord(const AlarmItem& a)
{
  if (!a.id || !a.name.length() || !validTimeString(a.time)) return false;
  if (a.relayMask && (!validTimeString(a.endTime) || a.endTime == a.time)) return false;
  if (!a.file.length() && !a.relayMask) return false;
  if (a.file.length() && (!safePath(a.file) || !isMP3(a.file))) return false;
  if (a.date.length() && !validDateString(a.date)) return false;
  if (!a.date.length() && (!a.daysMask || (a.daysMask & 0x80))) return false;
  return a.repeatCount>=1 && a.repeatCount<=20 && a.gain>=0.0f && a.gain<=3.0f;
}

void loadAlarmsFromSD()
{
  alarmCount=0; nextAlarmId=1;
  if (!SD.exists(ALARM_DATA_PATH)) return;
  File f=SD.open(ALARM_DATA_PATH,FILE_READ); if (!f) return;
  while (f.available() && alarmCount<MAX_ALARMS)
  {
    String line=f.readStringUntil('\n'); line.trim(); if(!line.length()) continue;
    String v[12]; int fieldCount=splitPipeFields(line,v,12);
    if(fieldCount!=10 && fieldCount!=12) continue;
    AlarmItem a;
    a.id=(uint32_t)strtoul(v[0].c_str(),nullptr,10); a.name=decodeStorageField(v[1]);
    a.time=decodeStorageField(v[2]); a.file=decodeStorageField(v[3]); a.daysMask=(uint8_t)v[4].toInt();
    a.date=decodeStorageField(v[5]); a.repeatCount=(uint8_t)v[6].toInt(); a.gain=v[7].toFloat();
    a.enabled=(v[8]=="1"); a.lastFired=decodeStorageField(v[9]);
    a.endTime=(fieldCount==12)?decodeStorageField(v[10]):String("");
    a.relayMask=(fieldCount==12)?(uint8_t)constrain(v[11].toInt(),0,255):0;
    if(!validAlarmRecord(a)) continue;
    alarms[alarmCount++]=a; if(a.id>=nextAlarmId) nextAlarmId=a.id+1;
  }
  f.close(); if(!nextAlarmId) nextAlarmId=1;
  Serial.printf("[ALARM] Loaded %d saved alarms\n",alarmCount);
}

bool saveAlarmsToSD()
{
  if(SD.exists(ALARM_TEMP_PATH)) SD.remove(ALARM_TEMP_PATH);
  File f=SD.open(ALARM_TEMP_PATH,FILE_WRITE); if(!f) return false;
  for(int i=0;i<alarmCount;++i)
  {
    const AlarmItem& a=alarms[i];
    f.print(a.id);f.print('|');f.print(encodeStorageField(a.name));f.print('|');f.print(encodeStorageField(a.time));f.print('|');
    f.print(encodeStorageField(a.file));f.print('|');f.print((int)a.daysMask);f.print('|');f.print(encodeStorageField(a.date));f.print('|');
    f.print((int)a.repeatCount);f.print('|');f.print(String(a.gain,3));f.print('|');f.print(a.enabled?'1':'0');f.print('|');
    f.print(encodeStorageField(a.lastFired));f.print('|');f.print(encodeStorageField(a.endTime));f.print('|');f.println((int)a.relayMask);
  }
  f.flush(); f.close();
  if(SD.exists(ALARM_BACKUP_PATH)) SD.remove(ALARM_BACKUP_PATH);
  bool had=SD.exists(ALARM_DATA_PATH);
  if(had && !SD.rename(ALARM_DATA_PATH,ALARM_BACKUP_PATH)){SD.remove(ALARM_TEMP_PATH);return false;}
  if(!SD.rename(ALARM_TEMP_PATH,ALARM_DATA_PATH)){if(had)SD.rename(ALARM_BACKUP_PATH,ALARM_DATA_PATH);SD.remove(ALARM_TEMP_PATH);return false;}
  if(had && SD.exists(ALARM_BACKUP_PATH)) SD.remove(ALARM_BACKUP_PATH);
  return true;
}

int findAlarmIndex(uint32_t id){for(int i=0;i<alarmCount;++i)if(alarms[i].id==id)return i;return -1;}

int saturdayIndexFromDate(int y,int m,int d){DateTime dt(y,m,d,0,0,0);return ((int)dt.dayOfTheWeek()+1)%7;}

bool schedulesOverlap(const AlarmItem& a,const AlarmItem& b)
{
  if(a.time!=b.time)return false;
  if(a.date.length()&&b.date.length())return a.date==b.date;
  if(a.date.length()&&!b.date.length()){int y=a.date.substring(0,4).toInt(),m=a.date.substring(5,7).toInt(),d=a.date.substring(8,10).toInt();return (b.daysMask&(1U<<saturdayIndexFromDate(y,m,d)))!=0;}
  if(!a.date.length()&&b.date.length())return schedulesOverlap(b,a);
  return (a.daysMask&b.daysMask)!=0;
}

String alarmScheduleText(const AlarmItem& a)
{
  if(a.date.length())return String("Once on ")+a.date;
  if(a.daysMask==127)return String("Every day");
  if(a.daysMask==31)return String("Sat-Wed (working days)");
  if(a.daysMask==96)return String("Thursday-Friday (weekend)");
  const char* names[]={"Saturday","Sunday","Monday","Tuesday","Wednesday","Thursday","Friday"};
  String out;
  for(int i=0;i<7;++i)if(a.daysMask&(1U<<i)){if(out.length())out+=", ";out+=names[i];}
  return out;
}

void appendAlarmFileOptions(String& html,const String& folder,int depth,int& count)
{
  if(depth>4||count>=100)return;
  File dir=SD.open(folder); if(!dir||!dir.isDirectory()){if(dir)dir.close();return;}
  File e;
  while((e=dir.openNextFile())&&count<100)
  {
    String n=getFileName(e.name()); bool isDir=e.isDirectory(); String path=(folder=="/")?"/"+n:folder+"/"+n; e.close();
    if(n.endsWith(".tmp")||n.indexOf("..")>=0)continue;
    if(isDir)appendAlarmFileOptions(html,path,depth+1,count);
    else if(isMP3(n)&&safePath(path)){String ep=htmlEscape(path);html+="<option value='"+ep+"'>"+ep+"</option>";++count;}
  }
  dir.close();
}

bool queueAudioCommand(const AudioCommand& command, uint32_t waitMs)
{
  if(!audioCommandQueue) return false;
  AudioCommand copy=command;
  copy.acknowledge=(waitMs>0);
  if(waitMs>0 && audioCommandAck) xSemaphoreTake(audioCommandAck,0);
  if(xQueueSend(audioCommandQueue,&copy,pdMS_TO_TICKS(100))!=pdTRUE) return false;
  if(waitMs==0) return true;
  return audioCommandAck && xSemaphoreTake(audioCommandAck,pdMS_TO_TICKS(waitMs))==pdTRUE;
}

bool stopAudioForStorageOperation()
{
  // این تابع از Task وب فراخوانی می‌شود و مالک sdMutex نیست.
  // آزادکردن Mutex از Task دیگر در FreeRTOS معتبر نیست و می‌تواند
  // باعث گیرکردن قفل یا توقف پخش شود. ابتدا فقط فرمان STOP را به
  // مالک صوتی (audioTask) می‌فرستیم و پس از تأیید، route قفل SD را می‌گیرد.
  AudioCommand c={};
  c.type=AC_STOP;
  return queueAudioCommand(c,3500);
}

void startAlarmPlayback(const AlarmItem& a)
{
  if(!a.file.length()) return;
  AudioCommand c={};
  c.type=AC_ALARM;
  c.value=(int32_t)a.id;
  c.gain=a.gain;
  c.repeats=a.repeatCount;
  snprintf(c.path,sizeof(c.path),"%s",a.file.c_str());
  if(!queueAudioCommand(c)) Serial.println("[AUDIO] Alarm command queue full");
}


int relayMinuteOfDay(const String& hhmm)
{
  if(!validTimeString(hhmm)) return -1;
  return hhmm.substring(0,2).toInt()*60 + hhmm.substring(3,5).toInt();
}

bool relayScheduleActive(const AlarmItem& a, const struct tm& nowFields)
{
  if(!a.enabled || !a.relayMask || !validTimeString(a.endTime)) return false;
  const int startM=relayMinuteOfDay(a.time), endM=relayMinuteOfDay(a.endTime);
  const int nowM=nowFields.tm_hour*60+nowFields.tm_min;
  const String today=dateKey(nowFields.tm_year+1900,nowFields.tm_mon+1,nowFields.tm_mday);
  DateTime todayDt(nowFields.tm_year+1900,nowFields.tm_mon+1,nowFields.tm_mday,0,0,0);
  DateTime prevDt(todayDt.unixtime()-86400);
  const String previousDate=dateKey(prevDt.year(),prevDt.month(),prevDt.day());
  const int todayDow=(nowFields.tm_wday+1)%7;
  const int previousDow=((int)prevDt.dayOfTheWeek()+1)%7;
  const bool overnight=endM<startM;
  if(a.date.length())
  {
    if(today==a.date) return nowM>=startM && (overnight || nowM<endM);
    if(overnight && previousDate==a.date && nowM<endM) return true;
    return false;
  }
  if(!overnight) return ((a.daysMask&(1U<<todayDow))!=0) && nowM>=startM && nowM<endM;
  const bool startedToday=((a.daysMask&(1U<<todayDow))!=0) && nowM>=startM;
  const bool carriedFromYesterday=((a.daysMask&(1U<<previousDow))!=0) && nowM<endM;
  return startedToday || carriedFromYesterday;
}

void writeRelayMask(uint8_t activeMask)
{
  const uint8_t output=(uint8_t)~activeMask;
  if(relayOutputKnown && output==lastRelayOutput) return;
  RelayWire.beginTransmission(RELAY_PCF_ADDRESS);
  RelayWire.write(output);
  const uint8_t err=RelayWire.endTransmission();
  if(err==0){lastRelayOutput=output;relayOutputKnown=true;relayEffectiveMask=activeMask;}
  else Serial.printf("[RELAY] PCF8574 write failed: %u\n",err);
}

void relaySchedulerTask(void* parameter)
{
  for(;;)
  {
    struct tm nowFields;
    bool evaluated=true;
    uint8_t scheduledMask=0;
    if(getClockFields(nowFields))
    {
      if(alarmMutex && xSemaphoreTake(alarmMutex,pdMS_TO_TICKS(100))==pdTRUE)
      {
        for(int i=0;i<alarmCount;++i)
          if(relayScheduleActive(alarms[i],nowFields)) scheduledMask|=alarms[i].relayMask;
        xSemaphoreGive(alarmMutex);
      }
      else evaluated=false;
    }
    // رله‌هایی که کاربر دستی کنترل کرده، از وضعیت زمان‌بندی مستقل می‌شوند.
    const uint8_t overrideMask=manualRelayOverrideMask;
    const uint8_t requested=(scheduledMask & (uint8_t)~overrideMask) |
                            (manualRelayMask & overrideMask);
    if(evaluated) writeRelayMask(requested);
    vTaskDelay(pdMS_TO_TICKS(500));
  }
}

void loadRelayNames()
{
  if(!SD.exists(RELAY_NAMES_PATH)) return;
  File f=SD.open(RELAY_NAMES_PATH,FILE_READ); if(!f) return;
  for(int i=0;i<8 && f.available();++i)
  {
    String line=f.readStringUntil('\\n'); line.trim();
    if(line.length())
    {
      String n=decodeStorageField(line);
      if(n.length() && n.length()<=32) relayNames[i]=n;
    }
  }
  f.close();
}

bool saveRelayNames()
{
  const char* tmp="/relay_names.tmp";
  const char* bak="/relay_names.bak";
  if(SD.exists(tmp)) SD.remove(tmp);
  File f=SD.open(tmp,FILE_WRITE); if(!f) return false;
  for(int i=0;i<8;++i) f.println(encodeStorageField(relayNames[i]));
  f.flush(); f.close();

  const bool hadOld=SD.exists(RELAY_NAMES_PATH);
  if(SD.exists(bak)) SD.remove(bak);
  if(hadOld && !SD.rename(RELAY_NAMES_PATH,bak)){SD.remove(tmp);return false;}
  if(!SD.rename(tmp,RELAY_NAMES_PATH))
  {
    if(hadOld) SD.rename(bak,RELAY_NAMES_PATH);
    SD.remove(tmp);
    return false;
  }
  if(hadOld && SD.exists(bak)) SD.remove(bak);
  return true;
}

void handleApiRelayNames()
{
  String j="[";
  for(int i=0;i<8;++i)
  {
    if(i) j+=",";
    j+=String((char)34)+jsonEscape(relayNames[i])+String((char)34);
  }
  j+="]";
  webServer.send(200,"application/json; charset=utf-8",j);
}

void handleRelayNamesPost()
{
  String proposed[8];
  for(int i=0;i<8;++i) proposed[i]=relayNames[i];
  for(int i=0;i<8;++i)
  {
    String key="relayName"+String(i);
    if(!webServer.hasArg(key.c_str())) continue;
    String n=webServer.arg(key.c_str()); n.trim();
    if(!n.length() || n.length()>32)
    {
      webServer.send(400,"text/plain","Each relay name must contain 1 to 32 characters.");
      return;
    }
    proposed[i]=n;
  }
  String oldNames[8];
  for(int i=0;i<8;++i){oldNames[i]=relayNames[i];relayNames[i]=proposed[i];}
  if(!saveRelayNames())
  {
    for(int i=0;i<8;++i) relayNames[i]=oldNames[i];
    webServer.send(500,"text/plain","Could not save relay names.");
    return;
  }
  webServer.send(200,"text/plain","OK");
}


void checkAlarms()
{
  if(!clockValid||uploadActive||millis()-lastAlarmPollMs<250)return;
  lastAlarmPollMs=millis();
  struct tm t;
  if(!getClockFields(t))return;
  if(alarmMutex && xSemaphoreTake(alarmMutex,pdMS_TO_TICKS(100))!=pdTRUE)return;
  String key=currentMinuteKey(t);
  if(key==lastSchedulerMinute){if(alarmMutex)xSemaphoreGive(alarmMutex);return;}
  lastSchedulerMinute=key;
  String today=dateKey(t.tm_year+1900,t.tm_mon+1,t.tm_mday);
  String hhmm=key.substring(11,16);
  int dow=(t.tm_wday+1)%7;
  AlarmItem toPlay;
  bool shouldPlay=false;
  for(int i=0;i<alarmCount;++i)
  {
    AlarmItem& item=alarms[i];
    if(!item.enabled||item.time!=hhmm||item.lastFired==key)continue;
    bool match=item.date.length()?(item.date==today):((item.daysMask&(1U<<dow))!=0);
    if(!match)continue;
    item.lastFired=key;
    if(item.date.length() && !item.relayMask)item.enabled=false;
    if(!saveAlarmsToSD())Serial.println("[ALARM] Warning: could not save firing marker");
    if(item.file.length()){toPlay=item;shouldPlay=true;}
    break;
  }
  if(alarmMutex)xSemaphoreGive(alarmMutex);
  if(shouldPlay)startAlarmPlayback(toPlay);
}

// ============================================================
// AUDIO STOP
// ============================================================

void stopAudio(bool preserveAlarmState)
{
  if (!preserveAlarmState && alarmPlaybackActive)
  {
    alarmPlaybackActive = false;
    alarmRepeatsRemaining = 0;
    activeAlarmId = 0;
    volumeGain = volumeBeforeAlarm;
    portENTER_CRITICAL(&volumeTargetMux); joystickVolumeTarget=volumeGain; portEXIT_CRITICAL(&volumeTargetMux);
  }
  if (mp3 != nullptr)
  {
    mp3->stop();
    delete mp3;
    mp3 = nullptr;
  }

  if (audioFile != nullptr)
  {
    delete audioFile;
    audioFile = nullptr;
  }

  if (audioOutput != nullptr)
  {
    delete audioOutput;
    audioOutput = nullptr;
  }

  playing = false;
  paused = false;
  seekBaseMs = 0;
  trackStartedMs = millis();
}

// ============================================================
// START TRACK
// ============================================================

bool startTrack(String path, uint32_t seekByte)
{
  // Do not reset the recovery guard when startTrack() is called by recovery itself.
  if (!audioRecoveryStartInProgress) audioRecoveryUsed = false;

  if (!SD.exists(path))
  {
    Serial.print("[AUDIO] FILE NOT FOUND: ");
    Serial.println(path);

    return false;
  }

  stopAudio(true);

  Serial.println();
  Serial.println("================================");
  Serial.print("[AUDIO] START: ");
  Serial.println(path);

  audioOutput = new PadhanisAudioOutputI2SEQ();

  if (audioOutput == nullptr)
  {
    Serial.println("[AUDIO] OUTPUT ALLOCATION FAILED");
    return false;
  }

  audioOutput->SetPinout(
    I2S_BCLK,
    I2S_LRC,
    I2S_DOUT
  );

  audioOutput->SetGain(volumeGain);
  audioOutput->SetEQ(eqBass,eqMid,eqTreble,eqEnabled);
  audioOutput->SetPlaybackSpeed(playbackSpeed);

  audioFile = new AudioFileSourceSD(
    path.c_str()
  );

  if (audioFile == nullptr)
  {
    Serial.println("[AUDIO] FILE ALLOCATION FAILED");

    stopAudio();

    return false;
  }

  if (seekByte > 0) {
    // Approximate byte seek; decoder searches for the next valid MP3 frame.
    audioFile->seek((int32_t)seekByte, SEEK_SET);
  }

  mp3 = new AudioGeneratorMP3();

  if (mp3 == nullptr)
  {
    Serial.println("[AUDIO] MP3 ALLOCATION FAILED");

    stopAudio();

    return false;
  }

  if (!mp3->begin(audioFile, audioOutput))
  {
    Serial.println("[AUDIO] MP3 BEGIN FAILED");

    stopAudio();

    return false;
  }

  currentTrack = path;
  File tf=SD.open(path); uint32_t fsz=tf?tf.size():0; if(tf)tf.close();
  // Duration estimate assumes 128 kbit/s CBR; VBR files may differ.
  trackDurationMs = fsz ? (uint32_t)(((uint64_t)fsz*8ULL*1000ULL)/128000ULL) : 0;
  seekBaseMs = (trackDurationMs && fsz) ? (uint32_t)(((uint64_t)seekByte*trackDurationMs)/fsz) : 0;
  trackStartedMs=millis();

  playing = true;
  paused = false;

  Serial.println("[AUDIO] PLAYING");

  return true;
}

// ============================================================
// PLAY CURRENT
// ============================================================

void playCurrent()
{
  if (playlistCount <= 0)
  {
    Serial.println("[PLAYER] PLAYLIST EMPTY");
    return;
  }

  if (currentIndex < 0)
    currentIndex = 0;

  if (currentIndex >= playlistCount)
    currentIndex = playlistCount - 1;

  startTrack(
    playlist[currentIndex]
  );
}

// ============================================================
// BUILD PLAYLIST FOR CURRENT FOLDER
// ============================================================

void sortPlaylist()
{
  for (int i = 0; i < playlistCount - 1; i++)
  {
    for (int j = i + 1; j < playlistCount; j++)
    {
      if (playlist[j].compareTo(playlist[i]) < 0)
      {
        String temp = playlist[i];

        playlist[i] = playlist[j];
        playlist[j] = temp;
      }
    }
  }
}

// ------------------------------------------------------------

void buildPlaylist()
{
  playlistCount = 0;
  currentIndex = -1;

  File dir = SD.open(currentFolder);

  if (!dir)
  {
    Serial.print("[PLAYLIST] OPEN FAILED: ");
    Serial.println(currentFolder);
    cachedCurrentFolderListJson = "[]";
    return;
  }

  if (!dir.isDirectory())
  {
    dir.close();

    Serial.print("[PLAYLIST] NOT DIRECTORY: ");
    Serial.println(currentFolder);
    cachedCurrentFolderListJson = "[]";
    return;
  }

  File entry;

  while (true)
  {
    entry = dir.openNextFile();

    if (!entry)
      break;

    if (!entry.isDirectory())
    {
      String name = getFileName(entry.name());

      if (isMP3(name))
      {
        String path;

        if (currentFolder == "/")
          path = "/" + name;
        else
          path = currentFolder + "/" + name;

        if (playlistCount < MAX_PLAYLIST)
        {
          playlist[playlistCount] = path;

          playlistCount++;
        }
      }
    }

    entry.close();
  }

  dir.close();

  sortPlaylist();

  Serial.println();
  Serial.println("[PLAYLIST] ----------------------");

  Serial.print("[PLAYLIST] FOLDER: ");
  Serial.println(currentFolder);

  Serial.print("[PLAYLIST] FILES: ");
  Serial.println(playlistCount);

  for (int i = 0; i < playlistCount; i++)
  {
    Serial.print("[PLAYLIST] ");
    Serial.print(i);
    Serial.print(" -> ");
    Serial.println(playlist[i]);
  }

  Serial.println("[PLAYLIST] ----------------------");

  if (playlistCount > 0)
  {
    currentIndex = 0;
    if (currentTrack.length())
      for (int i = 0; i < playlistCount; ++i)
        if (playlist[i] == currentTrack) { currentIndex = i; break; }
  }

  // فهرست پوشه جاری در زمان تغییرات ساخته می‌شود؛ باز کردن تب فایل‌ها
  // دیگر باعث اسکن کامل SD و نگه‌داشتن قفل هنگام پخش نمی‌شود.
  rebuildCurrentFolderListCache();
}

void rebuildCurrentFolderListCache()
{
  cachedCurrentFolderListJson = "[";
  File dir = SD.open(currentFolder);
  if (!dir || !dir.isDirectory())
  {
    if (dir) dir.close();
    cachedCurrentFolderListJson = "[]";
    return;
  }

  bool first = true;
  File entry;
  while ((entry = dir.openNextFile()))
  {
    String name = getFileName(entry.name());
    bool isDir = entry.isDirectory();
    if ((!isDir && !isMP3(name)) || name.endsWith(".tmp") ||
        name.endsWith(".uploading") || name.endsWith(".previous") ||
        name.indexOf("..") >= 0)
    {
      entry.close();
      continue;
    }

    String fullPath = currentFolder == "/" ? "/" + name : currentFolder + "/" + name;
    int index = -1;
    if (!isDir)
      for (int i = 0; i < playlistCount; ++i)
        if (playlist[i] == fullPath) { index = i; break; }

    if (!first) cachedCurrentFolderListJson += ",";
    first = false;
    cachedCurrentFolderListJson += "{\"n\":\"" + jsonEscape(name) +
      "\",\"d\":" + String(isDir ? "true" : "false") +
      ",\"s\":" + String((uint32_t)entry.size()) +
      ",\"i\":" + String(index) +
      ",\"p\":\"" + jsonEscape(fullPath) + "\"}";
    entry.close();
  }
  dir.close();
  cachedCurrentFolderListJson += "]";
}

// ============================================================
// NEXT
// ============================================================

void nextTrack()
{
  Serial.println("[WEB] NEXT");

  if (playlistCount <= 0)
  {
    Serial.println("[PLAYER] PLAYLIST EMPTY");
    return;
  }

  stopAudio();

  if (playMode == MODE_SHUFFLE)
  {
    if (playlistCount > 1)
    {
      int next;

      do
      {
        next = random(0, playlistCount);
      }
      while (next == currentIndex);

      currentIndex = next;
    }
  }
  else
  {
    currentIndex++;

    if (currentIndex >= playlistCount)
    {
      if (playMode == MODE_REPEAT_ALL)
      {
        currentIndex = 0;
      }
      else
      {
        currentIndex = playlistCount - 1;

        Serial.println("[PLAYER] END OF PLAYLIST");

        return;
      }
    }
  }

  playCurrent();
}

// ============================================================
// PREVIOUS
// ============================================================

void previousTrack()
{
  Serial.println("[WEB] PREVIOUS");

  if (playlistCount <= 0)
  {
    Serial.println("[PLAYER] PLAYLIST EMPTY");
    return;
  }

  stopAudio();

  currentIndex--;

  if (currentIndex < 0)
    currentIndex = playlistCount - 1;

  playCurrent();
}

// ============================================================
// TRACK FINISHED
// ============================================================

void trackFinished()
{
  Serial.println("[AUDIO] TRACK FINISHED");

  stopAudio(true);

  if (alarmPlaybackActive)
  {
    if (alarmRepeatsRemaining > 1)
    {
      --alarmRepeatsRemaining;
      if (startTrack(alarmPlaybackPath)) return;
    }
    alarmPlaybackActive = false;
    alarmRepeatsRemaining = 0;
    activeAlarmId = 0;
    volumeGain = volumeBeforeAlarm;
    Serial.println("[ALARM] Finished; master volume restored");
    return;
  }

  if (playlistCount <= 0)
    return;

  if (playMode == MODE_ONCE)
  {
    Serial.println("[PLAYER] MODE: ONCE");
    Serial.println("[PLAYER] STOPPED");

    return;
  }

  if (playMode == MODE_REPEAT_ONE)
  {
    Serial.println("[PLAYER] MODE: REPEAT ONE");

    playCurrent();

    return;
  }

  if (playMode == MODE_REPEAT_ALL)
  {
    Serial.println("[PLAYER] MODE: REPEAT ALL");

    currentIndex++;

    if (currentIndex >= playlistCount)
      currentIndex = 0;

    playCurrent();

    return;
  }

  if (playMode == MODE_SHUFFLE)
  {
    Serial.println("[PLAYER] MODE: SHUFFLE");

    if (playlistCount > 1)
    {
      int next;

      do
      {
        next = random(0, playlistCount);
      }
      while (next == currentIndex);

      currentIndex = next;
    }

    playCurrent();
  }
}

// ============================================================
// HTML PAGE
// ============================================================

const char INDEX_HTML[] PROGMEM = R"esp32html(
<!doctype html>
<html lang="fa" dir="rtl">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1,viewport-fit=cover">
<meta name="theme-color" content="#071127">
<title>پادهنیس | مدیریت صدا</title>
<style>
:root{--bg-img:url('/bg.jpg');--panel:rgba(12,22,52,.78);--border:rgba(90,140,255,.24);--cyan:#22d3ee;--magenta:#d946ef;--text:#e8f0ff;--muted:#8da2c8;--bad:#ff6b81;--ok:#34d399;--shadow:0 12px 34px rgba(0,0,0,.28)}
*{box-sizing:border-box}html,body{margin:0;min-height:100%;scroll-behavior:smooth}body{font:15px/1.65 Tahoma,"Segoe UI",system-ui,sans-serif;color:var(--text);background:var(--bg-img),radial-gradient(900px 500px at 85% -10%,rgba(34,211,238,.20),transparent),radial-gradient(700px 500px at 0 100%,rgba(217,70,239,.15),transparent),linear-gradient(160deg,#050b1f,#0a1a3f);background-size:cover;background-position:center;background-attachment:fixed;background-repeat:no-repeat;background-color:#050b1f}
:focus-visible{outline:2px solid var(--cyan);outline-offset:3px}button:active:not(:disabled){transform:translateY(1px)}button:focus-visible,a:focus-visible,input:focus-visible,select:focus-visible{outline-offset:3px}button,input,select{font:inherit}button{color:var(--text);background:rgba(255,255,255,.07);border:1px solid var(--border);border-radius:13px;padding:9px 13px;min-height:42px;cursor:pointer;transition:border-color .15s,background .15s}button:hover:not(:disabled){border-color:var(--cyan)}button:disabled{opacity:.45;cursor:not-allowed}a{color:inherit}.app{display:grid;min-height:100vh}.nav{position:fixed;bottom:0;inset-inline:0;z-index:5;background:rgba(5,11,31,.95);backdrop-filter:blur(14px);border-top:1px solid var(--border);padding:8px 5px calc(8px + env(safe-area-inset-bottom))}.brand{display:none}#tabs{display:flex;gap:3px}#tabs a{flex:1;display:flex;flex-direction:column;align-items:center;justify-content:center;gap:2px;padding:7px 2px;min-height:58px;color:var(--muted);text-decoration:none;font-size:10.5px;text-align:center;line-height:1.3;border-radius:12px}#tabs a i{font-style:normal;font-size:20px}#tabs a.on{color:var(--cyan);background:rgba(34,211,238,.10)}.navfoot{display:none}main{width:100%;max-width:1000px;margin:auto;padding:18px 14px 100px}.top{display:flex;align-items:center;justify-content:space-between;gap:12px;margin:2px 0 18px}.top h1{margin:0;font-size:clamp(20px,4vw,28px);letter-spacing:-.3px}.top p{margin:3px 0 0;color:var(--muted);font-size:13px}.pill{display:inline-flex;align-items:center;gap:6px;padding:4px 11px;border-radius:99px;font-size:12px;background:rgba(255,255,255,.08);color:var(--muted);white-space:nowrap}.pill:before{content:"";width:7px;height:7px;border-radius:50%;background:currentColor}.pill.ok{background:rgba(52,211,153,.14);color:var(--ok)}.pill.bad{background:rgba(255,107,129,.14);color:var(--bad)}.pg{display:none}.pg.on{display:block;animation:appear .18s ease-out}@keyframes appear{from{opacity:.65;transform:translateY(3px)}to{opacity:1;transform:none}}.card{background:var(--panel);border:1px solid var(--border);border-radius:20px;padding:18px;margin-bottom:14px;backdrop-filter:blur(12px);box-shadow:var(--shadow);min-width:0}.card h2,.card h3{margin:0 0 12px;font-size:16px}.muted,.note{color:var(--muted)}.note{font-size:12.5px;margin:8px 0}.small{font-size:12px}.split{display:grid;grid-template-columns:1fr;gap:14px}.player{text-align:center}.eyebrow{font-size:11px;color:var(--cyan);letter-spacing:1px}.art{width:112px;height:112px;margin:10px auto 12px;border-radius:50%;display:grid;place-items:center;overflow:hidden;font-size:40px;background:radial-gradient(circle at 30% 25%,#1e3a5f,#081226 72%);color:var(--cyan);box-shadow:0 0 28px rgba(34,211,238,.12);border:1px solid var(--border)}.art img{width:100%;height:100%;object-fit:cover}.art.no-cover .cover-fallback{display:block}.cover-fallback{display:none}.ctl svg{width:23px;height:23px;fill:currentColor;stroke:currentColor;stroke-width:1.5;stroke-linejoin:round}.ctl .main svg{width:28px;height:28px}.section-enable{appearance:none;width:17px;height:17px;vertical-align:-3px;border:1px solid var(--cyan);border-radius:5px;background:#071127;margin-inline-end:6px}.section-enable:checked{background:var(--cyan);box-shadow:inset 0 0 0 4px #071127}.section-disabled{opacity:.42;pointer-events:none}.play-file{width:40px;height:40px;min-width:40px!important;padding:7px!important;border-radius:50%;color:var(--cyan);display:grid;place-items:center}.play-file svg{width:20px;height:20px;fill:currentColor}.file-menu{position:relative;flex:none}.file-menu summary{list-style:none;cursor:pointer;width:36px;height:36px;border-radius:50%;display:grid;place-items:center;background:rgba(255,255,255,.07);font-size:20px}.file-menu summary::-webkit-details-marker{display:none}.file-menu[open] .file-actions{display:grid}.file-actions{display:none;position:absolute;z-index:8;inset-inline-end:0;top:39px;min-width:145px;padding:6px;background:#101d3c;border:1px solid var(--border);border-radius:13px;box-shadow:var(--shadow);gap:4px}.file-actions button{width:100%;text-align:right;min-height:36px;border:0;background:transparent;font-size:12px}.trk{font-size:18px;font-weight:700;word-break:break-word;direction:auto;min-height:30px}.state{font-size:12px;color:var(--muted);margin-top:3px}.ctl{direction:ltr;display:flex;justify-content:center;align-items:center;gap:9px;margin:17px 0 8px}.ctl button{width:48px;height:48px;border-radius:50%;padding:0;font-size:20px}.ctl .main{width:62px;height:62px;background:linear-gradient(135deg,var(--cyan),#3b82f6);color:#04101f;border:0;font-size:24px}.modes{display:flex;flex-wrap:wrap;gap:7px;justify-content:center;margin:12px 0}.modes button{font-size:12px;padding:7px 10px;min-height:36px}.modes button.on,.primary{background:linear-gradient(135deg,#0891b2,#7c3aed);border-color:transparent}.volhead{display:flex;align-items:center;justify-content:space-between;gap:10px;margin-top:15px;font-size:13px}.volhead strong{color:var(--cyan);direction:ltr}input[type=range]{direction:ltr;width:100%;accent-color:var(--cyan);height:30px;margin:3px 0}.home-seek-row{display:flex;direction:ltr;align-items:center;gap:10px}.home-seek-row input{flex:1;min-width:0}.speed-chip{min-width:58px;font-weight:800;color:var(--cyan);border-color:var(--cyan);direction:ltr}.quick-relay-head{margin-top:16px;margin-bottom:9px;text-align:right;font-size:13px;font-weight:700}.quick-relay-grid{display:grid;grid-template-columns:repeat(4,minmax(0,1fr));gap:7px}.quick-relay-grid button{min-width:0;padding:8px 4px;font-size:12px;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}.quick-relay-grid button.on{background:rgba(16,185,129,.2);border-color:var(--ok);color:var(--ok)}.hint{font-size:11px;color:var(--muted);text-align:right}.sys{display:grid;grid-template-columns:auto minmax(0,1fr);gap:9px 14px;margin:0;font-size:13px}.sys dt{color:var(--muted)}.sys dd{margin:0;word-break:break-word;text-align:left;direction:auto}.banner{padding:13px;border-radius:14px;margin-bottom:14px;border:1px solid var(--magenta);background:rgba(217,70,239,.09);font-size:13px}.banner code,.note code{direction:ltr;unicode-bidi:isolate;font-size:12px}.sectionhead{display:flex;align-items:center;justify-content:space-between;gap:12px;margin-bottom:12px}.sectionhead h2{margin:0}.crumbs{display:flex;flex-wrap:wrap;align-items:center;gap:6px;margin:10px 0}.crumbs button{font-size:12px;min-height:34px;padding:5px 10px}.list{display:grid;gap:7px}.item{display:flex;align-items:center;gap:8px;padding:10px;border-radius:14px;background:rgba(255,255,255,.045);border:1px solid rgba(90,140,255,.1);min-width:0}.item .nm{flex:1;min-width:0;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}.item small{display:block;color:var(--muted);white-space:normal;font-size:11px}.item button{min-width:40px;padding:5px 10px;min-height:38px}.item select{min-width:145px;max-width:58%;padding:7px 9px;border-radius:10px;background:#101d3c;color:var(--text);border:1px solid var(--border)}.danger{color:var(--bad)}.empty{padding:18px;text-align:center;border:1px dashed var(--border);border-radius:15px;color:var(--muted);font-size:13px}.formrow{display:grid;grid-template-columns:1fr;gap:10px}.field label{display:block;color:var(--muted);font-size:12px;margin-bottom:4px}.field input,.field select{width:100%;padding:10px 12px;margin:0;color:var(--text);background:rgba(2,8,28,.65);border:1px solid var(--border);border-radius:12px;min-height:44px}.field input[type=file]{padding:8px}.uploadbtn{width:100%;margin-top:9px;background:linear-gradient(135deg,#0891b2,#7c3aed);border:0}.progress{width:100%;height:10px;margin:10px 0;accent-color:var(--cyan)}.todo{display:flex;flex-wrap:wrap;gap:8px}.todo span{padding:5px 10px;border:1px dashed var(--magenta);border-radius:99px;font-size:12px;color:#f0abfc}.settingrow{display:flex;align-items:flex-start;justify-content:space-between;gap:12px;padding:12px 0;border-bottom:1px solid rgba(90,140,255,.12)}.settingrow:last-child{border-bottom:0}.settingrow span:first-child{color:var(--muted)}#toasts{position:fixed;top:10px;inset-inline:10px;z-index:9;display:grid;gap:6px;pointer-events:none}.toast{background:rgba(11,27,61,.96);border:1px solid var(--bad);border-radius:999px;padding:6px 12px;width:max-content;max-width:min(92vw,420px);margin:auto;box-shadow:0 6px 20px rgba(0,0,0,.25);font-size:11px;line-height:1.4;color:#ffe4e8}.toast.bad{border-color:var(--bad)}
input[type=range].volume-range{appearance:none;height:8px;border-radius:99px;background:linear-gradient(90deg,#22d3ee 0%,#22d3ee 83.333%,#f59e0b 83.333%,#f59e0b 91.667%,#ef4444 91.667%,#ef4444 100%);outline:none}input[type=range].volume-range::-webkit-slider-thumb{appearance:none;width:19px;height:19px;border-radius:50%;background:#f8fafc;border:3px solid #0891b2;box-shadow:0 1px 5px #0008}input[type=range].volume-range::-moz-range-thumb{width:15px;height:15px;border-radius:50%;background:#f8fafc;border:3px solid #0891b2}
.field input[type=checkbox],.modes input[type=checkbox]{appearance:none;width:19px;height:19px;min-height:19px;vertical-align:middle;border:1px solid rgba(125,160,220,.65);border-radius:6px;background:rgba(2,8,28,.7);display:inline-grid;place-content:center;cursor:pointer}.field input[type=checkbox]::before,.modes input[type=checkbox]::before{content:"";width:9px;height:5px;border:2px solid #04101f;border-top:0;border-right:0;transform:rotate(-45deg) scale(0);transition:transform .12s}.field input[type=checkbox]:checked,.modes input[type=checkbox]:checked{background:var(--cyan);border-color:var(--cyan)}.field input[type=checkbox]:checked::before,.modes input[type=checkbox]:checked::before{transform:rotate(-45deg) scale(1)}
.focus-alarm{outline:2px solid var(--cyan);background:rgba(34,211,238,.12)!important}.alarm-menu{position:relative;flex:none}.alarm-menu summary{list-style:none;cursor:pointer;width:34px;height:34px;border-radius:50%;display:grid;place-items:center;background:rgba(255,255,255,.07);font-size:20px}.alarm-menu summary::-webkit-details-marker{display:none}.alarm-menu[open] .alarm-actions{display:grid}.alarm-actions{display:none;position:absolute;z-index:4;inset-inline-end:0;top:38px;min-width:145px;padding:6px;background:#101d3c;border:1px solid var(--border);border-radius:13px;box-shadow:var(--shadow);gap:4px}.alarm-actions button{width:100%;text-align:right;min-height:36px;border:0;background:transparent;font-size:12px}.footnote{text-align:center;color:var(--muted);font-size:11px;margin:22px 0 0}
@media(min-width:760px){.app{grid-template-columns:240px minmax(0,1fr)}.nav{position:sticky;top:0;height:100vh;border:0;border-inline-end:1px solid var(--border);padding:24px 13px;display:flex;flex-direction:column}.brand{display:block;font-size:18px;font-weight:bold;margin-bottom:22px;padding:0 8px}.brand b{color:var(--cyan)}#tabs{flex-direction:column;gap:4px}#tabs a{flex-direction:row;justify-content:flex-start;gap:11px;font-size:14px;padding:12px;text-align:right}#tabs a i{width:28px;text-align:center}.navfoot{display:block;margin-top:auto;padding:12px 8px;border-top:1px solid var(--border)}main{padding:30px 28px 40px}.split{grid-template-columns:minmax(0,1.25fr) minmax(0,.85fr)}.formrow{grid-template-columns:1fr 1fr}.formrow .full{grid-column:1/-1}}
@media(min-width:1120px){main{padding-inline:40px}}
@media(prefers-reduced-motion:reduce){*,*::before,*::after{scroll-behavior:auto!important;animation:none!important;transition:none!important}}
 #settings.settings-locked article:not(:first-child) input:not(#settingsUiLock),#settings.settings-locked article:not(:first-child) select,#settings.settings-locked article:not(:first-child) button{pointer-events:none;opacity:.45} 
</style>
</head>
<body>
<div class="app">
<aside class="nav">
  <div class="brand">◉ <b>PADHANIS</b><br><span class="muted small">مدیریت هوشمند صدا</span></div>
  <nav id="tabs" aria-label="ناوبری اصلی">
    <a href="#home" class="on"><i>⌂</i><span>داشبورد</span></a>
    <a href="#alarms"><i>◷</i><span>زنگ‌ها و برنامه‌ها</span></a>
    <a href="#files"><i>▤</i><span>کارت حافظه</span></a>
    <a href="#today"><i>▦</i><span>برنامه امروز</span></a>
    <a href="#settings"><i>⚙</i><span>تنظیمات</span></a>
  </nav>
  <div class="navfoot"><div class="small muted">وضعیت دستگاه</div><span id="conn2" class="pill">در حال اتصال…</span><div class="small muted" style="margin-top:10px">اجرای محلی · بدون نیاز به اینترنت</div></div>
</aside>
<main>
  <header class="top"><div><h1 id="pagetitle">داشبورد</h1><p>کنترل‌کننده صوتی محلی ESP32</p></div><span id="conn" class="pill">در حال اتصال…</span></header>
  <div id="toasts" aria-live="polite"></div>
  <section id="home" class="pg on">
    <div class="split">
      <article class="card player">
        <div class="eyebrow">LOCAL AUDIO PLAYER</div><div class="art no-cover"><img id="coverArt" alt="جلد موسیقی" onerror="this.hidden=true;this.parentElement.classList.add('no-cover')" hidden><span class="cover-fallback">♫</span></div>
        <div id="trk" class="trk">در حال دریافت وضعیت…</div><div id="st" class="state">در انتظار ESP32</div>
        <div class="ctl" aria-label="کنترل پخش">
          <button data-a="/prev" aria-label="ترک قبلی" title="قبلی"><svg viewBox="0 0 24 24" aria-hidden="true"><path d="M5 5v14M19 6 8 12l11 6z"/></svg></button>
          <button data-a="/toggle" class="main" aria-label="پخش یا مکث"><svg id="transportIcon" viewBox="0 0 24 24" aria-hidden="true"><path d="M7 4 20 12 7 20z"/></svg></button>
          <button data-a="/next" aria-label="ترک بعدی"><svg viewBox="0 0 24 24" aria-hidden="true"><path d="M19 5v14M5 6l11 6-11 6z"/></svg></button>
        </div>
        <div id="modes" class="modes">
          <button data-m="once">یک‌بار</button><button data-m="repeat1">تکرار همین</button><button data-m="repeatall">تکرار همه</button><button data-m="shuffle">تصادفی</button>
        </div>
        <div class="volhead"><label><input class="section-enable" id="seekEnable" type="checkbox" checked> موقعیت پخش موسیقی</label><strong id="homePtime">00:00 / 00:00</strong></div>
        <div class="home-seek-row"><input id="homeSeekbar" type="range" min="0" max="100" step="1" value="0" aria-label="جابه‌جایی در موسیقی"><button id="homeSpeed" type="button" class="speed-chip" aria-label="تغییر سرعت پخش">1×</button></div>
        <div class="hint">سرعت‌های قابل انتخاب: ۰٫۵×، ۱×، ۱٫۵× و ۲×.</div>
        <div class="volhead"><label><input class="section-enable" id="volumeEnable" type="checkbox" checked> بلندی صدا (۰ تا ۱۲۰٪)</label><strong id="vv">—</strong></div>
        <input id="vol" class="volume-range" type="range" min="0" max="120" step="1" value="25" aria-label="بلندی صدا">
        <div class="hint">حداکثر تقویت دیجیتال به ۱۲۰٪ محدود شده است.</div>
        <div class="quick-relay-head"><label><input class="section-enable" id="relayEnable" type="checkbox" checked> کنترل دستی رله‌ها</label></div>
        <div id="quickRelays" class="quick-relay-grid"><div class="empty">در حال دریافت نام رله‌ها…</div></div>
        <div class="quick-relay-head"><label><input class="section-enable" id="eqLock" type="checkbox" checked> قفل تنظیمات اکولایزر</label></div><div class="volhead"><label for="eqbass">بیس</label><strong id="eqbv">0 dB</strong></div><input id="eqbass" type="range" min="-12" max="12" value="0" step="1"><div class="volhead"><label for="eqmid">میدرنج</label><strong id="eqmv">0 dB</strong></div><input id="eqmid" type="range" min="-12" max="12" value="0" step="1"><div class="volhead"><label for="eqtreble">تریبل</label><strong id="eqtv">0 dB</strong></div><input id="eqtreble" type="range" min="-12" max="12" value="0" step="1"><button id="eqreset" class="primary">ریست اکولایزر</button>
      </article>
      <article class="card"><h2>وضعیت سیستم</h2><dl id="sys" class="sys"><dt>اتصال</dt><dd>در حال بررسی</dd></dl><p class="note">این اطلاعات از فریمور ESP32 دریافت می‌شود. امکاناتی که فریمور ندارد، به‌صورت قابلیت فعال نمایش داده نمی‌شوند.</p></article>
    </div>
    <article class="card"><h2>دسترسی سریع</h2><div class="modes" style="justify-content:flex-start"><button class="primary" onclick="location.hash='#files'">باز کردن کارت حافظه</button><button onclick="location.hash='#settings'">مشاهده تنظیمات</button></div><p class="note">برای کارکرد این صفحه، به شبکه Wi-Fi خود ESP32 وصل شوید و آدرس محلی دستگاه را در مرورگر باز کنید.</p></article>
  </section>
  <section id="player" class="pg">
    <article class="card player"><div class="eyebrow">NOW PLAYING</div><div class="art no-cover"><img id="playerCoverArt" alt="جلد موسیقی" onerror="this.hidden=true;this.parentElement.classList.add('no-cover')" hidden><span class="cover-fallback">♫</span></div><div id="ptrk" class="trk">موسیقی انتخاب نشده</div><div id="pst" class="state">آماده پخش</div><div class="ctl"><button data-a="/prev" title="موسیقی قبلی"><svg viewBox="0 0 24 24"><path d="M5 5v14M19 6 8 12l11 6z"/></svg></button><button data-a="/toggle" class="main" title="پخش / مکث"><svg class="transportIcon2" viewBox="0 0 24 24"><path d="M7 4 20 12 7 20z"/></svg></button><button data-a="/next" title="موسیقی بعدی"><svg viewBox="0 0 24 24"><path d="M19 5v14M5 6l11 6-11 6z"/></svg></button></div><div class="volhead"><label for="seekbar">زمان موسیقی</label><strong id="ptime">00:00 / 00:00</strong></div><input id="seekbar" type="range" min="0" max="100" step="1" value="0" aria-label="جابه‌جایی در موسیقی"><div class="volhead"><label for="pvol">بلندی صدا (۰ تا ۱۲۰٪)</label><strong id="pvv">—</strong></div><input id="pvol" class="volume-range" type="range" min="0" max="120" step="1" value="25"><p class="note">برای جلوگیری از تقه و لگ، تغییر صدا پس از رسیدن درخواست به فریمور اعمال می‌شود. بالاتر از ۱۰۰٪ ممکن است اعوجاج ایجاد کند.</p></article>

    <article class="card"><div class="sectionhead"><h2>انتخاب موسیقی</h2><button onclick="location.hash='#files'">مرور پوشه‌ها</button></div><div id="playerlist" class="list"><div class="empty">برای انتخاب موسیقی، کارت حافظه را باز کنید.</div></div></article>
  </section>
  <section id="alarms" class="pg">
    <article class="card"><h2>ساعت دستگاه</h2><div id="alban" class="banner">در حال بررسی ساعت…</div><form id="clockform" class="formrow"><div class="field full"><label for="clockdt">تاریخ و ساعت</label><input id="clockdt" name="dt" type="datetime-local" required></div><button class="primary" type="submit">تنظیم ساعت دستگاه</button></form><p class="note">برای حفظ ساعت پس از قطع برق، ماژول DS3231 باید نصب باشد.</p></article>
    <article class="card"><h2>افزودن زنگ</h2><form id="alarmform" class="formrow"><div class="field"><label>نام زنگ</label><input name="alarmName" maxlength="48" value="زنگ جدید" required></div><div class="field"><label>ساعت</label><input name="alarmTime" type="time" required></div><div class="field"><label>موسیقی (اختیاری برای برنامه رله‌ای)</label><select id="alarmFile" name="alarmFile"><option value="">در حال بارگذاری فایل‌ها…</option></select></div><div class="field"><label>ساعت پایان گروه رله</label><input name="relayEndTime" type="time"></div><div class="field full"><label>رله‌های این برنامه</label><div class="modes"><label><input type="checkbox" name="r0"> <span id="relayLabel0">رله ۱</span></label><label><input type="checkbox" name="r1"> <span id="relayLabel1">رله ۲</span></label><label><input type="checkbox" name="r2"> <span id="relayLabel2">رله ۳</span></label><label><input type="checkbox" name="r3"> <span id="relayLabel3">رله ۴</span></label><label><input type="checkbox" name="r4"> <span id="relayLabel4">رله ۵</span></label><label><input type="checkbox" name="r5"> <span id="relayLabel5">رله ۶</span></label><label><input type="checkbox" name="r6"> <span id="relayLabel6">رله ۷</span></label><label><input type="checkbox" name="r7"> <span id="relayLabel7">رله ۸</span></label></div></div><div class="field"><label>الگو</label><select name="schedule" id="schedule"><option value="daily">هر روز</option><option value="workdays">شنبه تا چهارشنبه</option><option value="weekend">پنجشنبه و جمعه</option><option value="custom">روزهای انتخابی</option><option value="once">یک‌بار در تاریخ مشخص</option></select></div><div class="field" id="datefield" hidden><label>تاریخ زنگ یک‌باره</label><input name="alarmDate" type="date"></div><div class="field"><label>تعداد پخش (۱ تا ۲۰)</label><input name="alarmRepeat" type="number" min="1" max="20" value="1" required></div><div class="field"><label>صدای زنگ (۰ تا ۱۲۰٪)</label><input name="alarmGain" type="number" min="0" max="120" step="1" value="50" required></div><div class="field"><label><input name="alarmEnabled" type="checkbox" checked> فعال باشد</label></div><div id="customdays" class="field full" hidden><label>روزهای هفته (شنبه تا جمعه)</label><div class="modes"><label><input type="checkbox" name="d0" checked> ش</label><label><input type="checkbox" name="d1" checked> ی</label><label><input type="checkbox" name="d2" checked> د</label><label><input type="checkbox" name="d3" checked> س</label><label><input type="checkbox" name="d4" checked> چ</label><label><input type="checkbox" name="d5"> پ</label><label><input type="checkbox" name="d6"> ج</label></div></div><button class="uploadbtn" type="submit">ذخیره زنگ</button></form></article>
    <article class="card"><h2>زنگ‌های ذخیره‌شده</h2><div id="allist" class="list"><div class="empty">در حال بارگذاری…</div></div></article>
  </section>
  <section id="files" class="pg">
    <article class="card"><div class="sectionhead"><h2>مدیریت کارت حافظه</h2><div><button id="new-folder">＋ پوشه جدید</button> <button id="refresh-files">↻ تازه‌سازی</button></div></div><div class="modes" id="memory-views"><button type="button" data-memory-view="folder" class="on">پوشه فعلی</button><button type="button" data-memory-view="music">مشاهده همه موزیک‌ها</button><button type="button" data-memory-view="all">مشاهده همه فایل‌ها</button></div><div class="muted small">پوشه فعلی</div><div id="folder" dir="auto">/</div><div id="crumbs" class="crumbs"></div><div id="flist" class="list"><div class="empty">در حال خواندن کارت…</div></div></article>
    <article class="card"><h2>بارگذاری فایل صوتی</h2><p class="note">فقط فایل MP3 پشتیبانی می‌شود. هنگام شروع بارگذاری، پخش موسیقی متوقف می‌شود تا کارت حافظه تماماً روی دریافت فایل تمرکز کند. فایل ابتدا به‌صورت موقت نوشته و پس از بررسی اندازه، جایگزین نهایی می‌شود.</p><form id="up"><div class="field"><label for="upf">انتخاب فایل MP3</label><input id="upf" type="file" accept=".mp3,audio/mpeg" required></div><button class="uploadbtn" type="submit">بارگذاری در پوشه فعلی</button><progress id="prog" class="progress" max="100" value="0" hidden></progress></form></article>
  </section>
  <section id="today" class="pg"><article class="card"><h2>برنامه امروز</h2><p id="tdate" class="muted"></p><div id="tlist"><div class="banner">برنامه امروز تا زمان اضافه شدن زمان‌بند واقعی و API ساعت در فریمور قابل محاسبه نیست.</div></div></article></section>
  <section id="settings" class="pg">
    <article class="card"><label><input id="settingsUiLock" type="checkbox"> قفل موقت کنترل‌های صفحه تنظیمات</label><p class="note">برای فعال‌کردن دوباره کنترل‌ها، همین گزینه را خاموش کن.</p></article>

    <article class="card"><h2>اطلاعات دستگاه</h2><dl id="sinfo" class="sys"></dl></article>
     <article class="card"><h2>مدیریت شبکه و امنیت</h2>
      <p class="note">امکانات عادی دستگاه عمومی است؛ این بخش فقط برای مدیران است.</p>
      <div class="field"><label>MAC دستگاه مدیر</label><input id="secMacSelf" maxlength="17" placeholder="AA:BB:CC:DD:EE:FF"></div>
      <div class="field"><label>رمز مشترک مدیران</label><input id="secPwLogin" type="password"></div>
      <button id="secLogin" type="button">ثبت اولین مدیر / ورود</button>
      <div id="secPanel" hidden>
       <h3>تغییر Wi-Fi</h3><input id="secSSID" maxlength="32" placeholder="نام شبکه"><input id="secWifiPw" type="password" maxlength="63" placeholder="رمز جدید (حداقل ۸ نویسه)"><button id="secSaveWifi" type="button">ذخیره شبکه</button>
       <h3>دستگاه‌های متصل</h3><div id="secConnected" class="list"></div>
       <h3>فیلترها</h3><label><input id="secWhite" type="checkbox"> Whitelist</label><label><input id="secBlack" type="checkbox"> Blacklist</label><div id="secLists"></div>
       <h3>مدیران</h3><div id="secAdmins"></div><input id="secAddMac" maxlength="17" placeholder="MAC مدیر جدید"><button id="secAdd" type="button">افزودن مدیر</button>
       <h3>بازگردانی به حالت عمومی</h3><p class="note">پس از تأیید وب، باید عملیات روی نمایشگر خود دستگاه نیز تأیید شود.</p><button id="secPublicReset" type="button">درخواست بازگردانی عمومی</button>
       <h3>تغییر رمز مدیران</h3><input id="secOld" type="password" placeholder="رمز فعلی"><input id="secNew" type="password" placeholder="رمز جدید"><input id="secAgain" type="password" placeholder="تکرار رمز"><button id="secChange" type="button">تغییر رمز مشترک</button>
      </div>
    </article>
    <article class="card"><h2>نام‌گذاری ۸ رله</h2><form id="relaynames" class="formrow"><div class="field"><label>نام رله ۱</label><input name="relayName0" maxlength="32" required></div><div class="field"><label>نام رله ۲</label><input name="relayName1" maxlength="32" required></div><div class="field"><label>نام رله ۳</label><input name="relayName2" maxlength="32" required></div><div class="field"><label>نام رله ۴</label><input name="relayName3" maxlength="32" required></div><div class="field"><label>نام رله ۵</label><input name="relayName4" maxlength="32" required></div><div class="field"><label>نام رله ۶</label><input name="relayName5" maxlength="32" required></div><div class="field"><label>نام رله ۷</label><input name="relayName6" maxlength="32" required></div><div class="field"><label>نام رله ۸</label><input name="relayName7" maxlength="32" required></div><button class="primary" type="submit">ذخیره نام رله‌ها</button></form><p class="note">PCF8574 با آدرس 0x20، باس مستقل GPIO16 و GPIO17، خروجی active-low.</p></article>
    <article class="card"><h2>تنظیمات نمایشگر</h2><p class="note">روشنایی بک‌لایت از GPIO2 (D2) کنترل می‌شود. کنتراست مستقل در درایور فعلی پشتیبانی نمی‌شود.</p><div class="field"><label for="displayBrightness">روشنایی: <strong id="displayBrightnessValue">۷۱٪</strong></label><input id="displayBrightness" type="range" min="5" max="255" value="180"></div><div class="field"><label><input id="displayAlways" type="checkbox"> همیشه روشن (Always On)</label></div><div class="field"><label for="displayTimeout">خاموشی خودکار پس از (دقیقه)</label><select id="displayTimeout"><option value="1">۱ دقیقه</option><option value="2">۲ دقیقه</option><option value="5" selected>۵ دقیقه</option><option value="10">۱۰ دقیقه</option><option value="15">۱۵ دقیقه</option><option value="30">۳۰ دقیقه</option><option value="60">۶۰ دقیقه</option><option value="120">۱۲۰ دقیقه</option></select></div><div class="field"><label for="backGesture">عملکرد BACK در منوی فیزیکی</label><select id="backGesture"><option value="0">سه بار کلیک</option><option value="1">نگه‌داشتن کلید به مدت ۱٫۲ ثانیه</option></select></div><button id="saveDisplay" class="primary" type="button">ذخیره تنظیمات نمایشگر</button><p class="note" id="displayNote">تایمر با فعالیت معتبر جوی‌استیک بازنشانی می‌شود.</p></article><article class="card"><h2>کنترل جوی‌استیک</h2><p class="note">برای هر فرمان یک عملکرد انتخاب کن؛ عملکردهای فعال تکراری نیستند. با غیرفعال‌کردن یک فرمان، عملکرد آزادشده دوباره در فهرست فرمان‌های دیگر ظاهر می‌شود. چهار کلیک برای ورود/خروج از صفحهٔ رله‌ها ثابت است. تنظیمات در حافظهٔ داخلی ESP32 ذخیره می‌شوند.</p><div id="joyMap" class="list"><div class="empty">در حال خواندن تنظیمات جوی‌استیک…</div></div><p class="note">GPIO34 و GPIO35 و کلید GPIO4 بدون تغییر باقی می‌مانند.</p></article>
    <article class="card"><h2>تنظیم سریع</h2><p class="muted small">این عمل صدا را روی ۲۵٪ تنظیم می‌کند و حالت پخش را به «یک‌بار» برمی‌گرداند.</p><button id="reset" class="primary">بازگردانی تنظیم پخش</button></article>
  </section>
  <div class="footnote">PADHANIS AUDIO · ESP32 LOCAL WEB INTERFACE</div>
</main>
</div>
<script>
'use strict';
const $=s=>document.querySelector(s), $$=s=>[...document.querySelectorAll(s)];
const h=(t,a,...c)=>{const e=document.createElement(t);for(const k in a||{}){const v=a[k];if(k==='class')e.className=v;else if(k.slice(0,2)==='on')e.addEventListener(k.slice(2),v);else e.setAttribute(k,v)}for(const x of c){if(x instanceof Node)e.append(x);else e.append(document.createTextNode(String(x)))}return e};
const fa=n=>Number(n).toLocaleString('fa-IR');
const MODE=['once','repeat1','repeatall','shuffle'];
let RELAY_NAMES=Array.from({length:8},(_,i)=>'رله '+(i+1));
const TODO=[];
let S=null,CUR=[],TM=null,AL=[],alOK=null,tmOK=null,q=Promise.resolve(),fails=0,busy=false,F='/',page='home';
function req(path,o={},ms=7000){const run=()=>{const c=new AbortController(),t=setTimeout(()=>c.abort(),ms),headers=Object.assign({},o.headers||{}),token=localStorage.getItem('padh_admin_token');if(token)headers['X-Admin-Token']=token;return fetch(path,Object.assign({signal:c.signal,cache:'no-store'},o,{headers})).finally(()=>clearTimeout(t))};const p=q.then(run,run);q=p.catch(()=>{});return p}
function toast(m,bad=false){if(!bad)return;const t=h('div',{class:'toast bad'},m);$('#toasts').append(t);setTimeout(()=>t.remove(),3200)}
function setConn(ok,msg){for(const s of ['#conn','#conn2']){const c=$(s);if(c){c.textContent=msg;c.className='pill '+(ok?'ok':'bad')}}}
function tmText(){return TM?new Intl.DateTimeFormat('fa-IR-u-ca-persian',{dateStyle:'full',timeStyle:'short'}).format(new Date(TM.y,TM.m-1,TM.d,TM.h,TM.i,TM.s||0)):(tmOK===false?'نیازمند پشتیبانی ساعت RTC در فریمور':'نامشخص')}
async function status(){try{const r=await req('/api/status');if(!r.ok)throw Error('status');S=await r.json();fails=0;setConn(true,'متصل');renderHome();if(page==='settings')renderSettings()}catch(e){fails++;if(fails>1)S=null;setConn(false,fails>1?'ارتباط با ESP32 قطع است':'در انتظار ESP32…');renderHome()}}
async function loadTime(){try{const r=await req('/api/time');tmOK=r.ok;TM=r.ok?await r.json():null}catch(e){tmOK=false;TM=null}if(page==='home')renderHome()}
function mmss(ms){ms=Math.max(0,Math.floor((Number(ms)||0)/1000));return String(Math.floor(ms/60)).padStart(2,'0')+':'+String(ms%60).padStart(2,'0')}
function setVolTint(el){if(!el)return;el.style.background='linear-gradient(90deg,#22d3ee 0%,#22d3ee 83.333%,#f59e0b 83.333%,#f59e0b 91.667%,#ef4444 91.667%,#ef4444 100%)'}
function renderHome(){const ok=!!S;if(ok){const dur=Number(S.durationMs)||0,pos=Number(S.positionMs)||0;const bar=$('#homeSeekbar');if(bar&&document.activeElement!==bar)bar.value=dur?Math.min(100,Math.round(pos*100/dur)):0;const tm=$('#homePtime');if(tm)tm.textContent=mmss(pos)+' / '+mmss(dur);const sp=$('#homeSpeed');if(sp)sp.textContent=(Number(S.speed)||1)+'×';const relayMask=Number(S.relayMask)||0;$$('#quickRelays button[data-quick-relay]').forEach(b=>{const active=(relayMask&(1<<Number(b.dataset.quickRelay)))!==0;b.classList.toggle('on',active);b.setAttribute('aria-pressed',active?'true':'false')})}if($('#seekbar')&&ok){const dur=Number(S.durationMs)||0,pos=Number(S.positionMs)||0;if(document.activeElement!==$('#seekbar'))$('#seekbar').value=dur?Math.min(100,Math.round(pos*100/dur)):0;$('#ptime').textContent=mmss(pos)+' / '+mmss(dur)}if($('#eqLock'))$('#eqLock').checked=window.eqLocked!==false;if($('#eqbass')&&ok){if(document.activeElement!==$('#eqbass'))$('#eqbass').value=S.bass||0;if(document.activeElement!==$('#eqmid'))$('#eqmid').value=S.mid||0;if(document.activeElement!==$('#eqtreble'))$('#eqtreble').value=S.treble||0;$('#eqbv').textContent=($('#eqbass').value>0?'+':'')+$('#eqbass').value+' dB';$('#eqmv').textContent=($('#eqmid').value>0?'+':'')+$('#eqmid').value+' dB';$('#eqtv').textContent=($('#eqtreble').value>0?'+':'')+$('#eqtreble').value+' dB'}$('#trk').textContent=ok?(S.track||'هیچ ترکی پخش نمی‌شود'):'—';$('#st').textContent=ok?(S.playing?'در حال پخش':S.paused?'در مکث':'متوقف'):'وضعیت نامشخص';if($('#ptrk'))$('#ptrk').textContent=ok?(S.track||'موسیقی انتخاب نشده'):'—';const playingNow=!!(ok&&S.playing&&!S.paused);const iconPath=playingNow?'M6 4h4v16H6z M14 4h4v16h-4z':'M7 4 20 12 7 20z';const ti=$('#transportIcon');if(ti)ti.innerHTML='<path d="'+iconPath+'"/>';const ti2=$('.transportIcon2');if(ti2)ti2.innerHTML='<path d="'+iconPath+'"/>';if(ok&&S.track){const key=(S.folder||'/')+'/'+S.track;if(window.coverKey!==key){window.coverKey=key;['coverArt','playerCoverArt'].forEach(id=>{const im=$('#'+id);if(im){im.hidden=false;im.parentElement.classList.remove('no-cover');im.src='/cover?t='+encodeURIComponent(key)+'&v='+Date.now()}})}}else{['coverArt','playerCoverArt'].forEach(id=>{const im=$('#'+id);if(im){im.hidden=true;im.parentElement.classList.add('no-cover')}})}if($('#pst'))$('#pst').textContent=ok?(S.playing?'در حال پخش':S.paused?'در مکث':'متوقف'):'وضعیت نامشخص';if($('#pvol')&&ok&&document.activeElement!==$('#pvol'))$('#pvol').value=S.volume;if($('#pvv'))$('#pvv').textContent=ok?fa(S.volume)+'٪':'—';$$('#modes button').forEach((b,i)=>b.classList.toggle('on',ok&&S.mode===i));if(ok&&document.activeElement!==$('#vol'))$('#vol').value=S.volume;$('#vv').textContent=ok?fa(S.volume)+'٪':'—';if($('#pvol'))setVolTint($('#pvol'));if($('#vol'))setVolTint($('#vol'));$$('.ctl button,#modes button,#vol').forEach(b=>b.disabled=!ok);applySectionLocks();const dl=$('#sys');dl.replaceChildren();const row=(k,v)=>dl.append(h('dt',{},k),h('dd',{},v));row('اتصال',$('#conn').textContent);if(ok){row('پوشه فعال',S.folder||'/');row('تعداد فایل‌های صوتی',fa(S.count||0));row('کارت حافظه',S.sdTotal!=null?`${fa(S.sdUsed)} از ${fa(S.sdTotal)} مگابایت`:'اطلاعات ظرفیت موجود نیست');if(S.upload)row('بارگذاری','در حال انجام')}row('ساعت و تاریخ',tmText())}
async function act(path){try{const r=await req(path);if(!r.ok)throw Error('request');await status();if(/^\/(play|next|prev|playfile)/.test(path)&&S&&!S.playing&&!S.paused)toast('پخش آغاز نشد؛ فایل یا فهرست پخش را بررسی کنید',true)}catch(e){toast('درخواست ناموفق بود؛ ارتباط ESP32 را بررسی کنید',true)}}
$$('.ctl button').forEach(b=>b.addEventListener('click',()=>act(b.dataset.a)));
if($('#pvol')){$('#pvol').addEventListener('change',async e=>{const v=Math.min(120,Math.max(0,+e.target.value));await act('/volume?v='+v)})}
$$('#modes button').forEach(b=>b.addEventListener('click',()=>act('/mode?m='+b.dataset.m)));
$('#vol').addEventListener('input',e=>{$('#vv').textContent=fa(e.target.value)+'٪';setVolTint(e.target)});if($('#pvol'))$('#pvol').addEventListener('input',e=>setVolTint(e.target));
$('#vol').addEventListener('change',async e=>{const v=Math.min(120,Math.max(0,+e.target.value));await act('/volume?v='+v);if(S&&S.volume!==v)toast('مقدار اعمال‌شده: '+fa(S.volume)+'٪',true)});
function fmt(b){return b==null?'':b<1024?fa(b)+' B':b<1048576?fa(Math.round(b/1024))+' KB':fa((b/1048576).toFixed(1))+' MB'}
function full(n){return (F==='/'?'':F)+'/'+n}
async function fileOp(url){try{const r=await req(url);if(!r.ok)throw Error(await r.text());await loadFiles(F);toast('عملیات فایل انجام شد')}catch(e){toast('عملیات انجام نشد: '+(e.message||'خطا'),true)}}function GenDownload(path){location.href='/download?path='+encodeURIComponent(path)}
let memoryView='folder';
async function moveFileTo(path){const destFolder=prompt('مسیر پوشه مقصد را وارد کن (مثلاً /Music یا /):','/');if(destFolder===null)return;let d=destFolder.trim().replace(/\\/g,'/');if(!d.startsWith('/'))d='/'+d;d=d.replace(/\/+$/,'')||'/';const name=path.substring(path.lastIndexOf('/')+1);const dst=(d==='/'?'':d)+'/'+name;try{const r=await req('/move?path='+encodeURIComponent(path)+'&dest='+encodeURIComponent(dst));if(!r.ok)throw Error();toast('فایل منتقل شد');await loadFiles()}catch(_){toast('انتقال انجام نشد؛ مسیر مقصد باید وجود داشته و فایل هم‌نام نداشته باشد',true)}}
async function loadGlobalFiles(mode){memoryView=mode;$$('#memory-views button').forEach(b=>b.classList.toggle('on',b.dataset.memoryView===mode));const box=$('#flist');box.replaceChildren(h('div',{class:'empty'},'در حال خواندن کارت حافظه…'));try{const endpoint=mode==='music'?'/api/mp3':'/api/all-files';const r=await req(endpoint);if(!r.ok)throw Error();const paths=await r.json();box.replaceChildren();$('#folder').textContent=mode==='music'?'تمام پوشه‌ها · فقط موزیک': 'تمام پوشه‌ها · همه فایل‌ها';$('#crumbs').replaceChildren();if(!paths.length){box.append(h('div',{class:'empty'},'فایلی پیدا نشد.'));return}for(const path of paths){const name=path.substring(path.lastIndexOf('/')+1),isMusic=/\.mp3$/i.test(path);const row=h('div',{class:'item'},h('span',{class:'nm',dir:'auto'},(isMusic?'🎵 ':'📄 ')+name,h('small',{},path)));if(isMusic){const play=h('button',{class:'play-file','aria-label':'پخش',onclick:async()=>{const folder=path.substring(0,path.lastIndexOf('/'))||'/';const base=path.substring(path.lastIndexOf('/')+1);try{const fr=await req('/folder?path='+encodeURIComponent(folder));if(!fr.ok)throw Error();const lr=await req('/api/list');if(!lr.ok)throw Error();const entries=await lr.json();const found=entries.find(x=>!x.d&&x.n===base);if(!found||!(found.i>=0))throw Error();await act('/playfile?i='+found.i)}catch(_){toast('پخش فایل ناموفق بود',true)}}},'▶');row.append(play)}const menu=h('details',{class:'file-menu'},h('summary',{'aria-label':'گزینه‌ها'},'⋮'),h('div',{class:'file-actions'}));const add=(label,fn,danger=false)=>menu.querySelector('.file-actions').append(h('button',{class:danger?'danger':'',onclick:async()=>{menu.open=false;await fn()}},label));add('انتقال به پوشه…',()=>moveFileTo(path));add('دریافت فایل',()=>GenDownload(path));add('حذف',async()=>{if(confirm('این فایل حذف شود؟')){const rr=await req('/delete?path='+encodeURIComponent(path));if(!rr.ok)toast('حذف ناموفق بود',true);else await loadGlobalFiles(mode)}},true);row.append(menu);box.append(row)}}catch(_){box.replaceChildren(h('div',{class:'empty'},'خواندن فهرست کامل کارت حافظه ناموفق بود.'));toast('خطا در خواندن فایل‌ها',true)}}
$('#memory-views').addEventListener('click',e=>{const b=e.target.closest('button[data-memory-view]');if(!b)return;if(b.dataset.memoryView==='folder'){memoryView='folder';loadFiles()}else loadGlobalFiles(b.dataset.memoryView)});
async function loadFiles(go){memoryView='folder';$$('#memory-views button').forEach(b=>b.classList.toggle('on',b.dataset.memoryView==='folder'));const box=$('#flist');box.replaceChildren(h('div',{class:'empty'},'در حال بارگذاری…'));try{if(go!==undefined&&go!==F){const r=await req('/folder?path='+encodeURIComponent(go));if(!r.ok)throw Error('folder')}await status();if(!S)throw Error('status');F=S.folder||'/';$('#folder').textContent=F;const r=await req('/api/list');if(!r.ok)throw Error('list');CUR=await r.json();CUR.sort((a,b)=>(Number(b.d)-Number(a.d))||a.n.localeCompare(b.n));box.replaceChildren();if($('#playerlist')){const pb=$('#playerlist');pb.replaceChildren();for(const it of CUR){if(it.d)continue;const p=it.p||full(it.n);pb.append(h('div',{class:'item'},h('span',{class:'nm',dir:'auto'},'🎵 '+it.n),h('button',{class:'primary',onclick:()=>{location.hash='#player';act('/playfile?i='+it.i)}},'انتخاب و پخش')))}}if(F!=='/')box.append(h('div',{class:'item'},h('span',{class:'nm'},'📁 ..'),h('button',{onclick:()=>loadFiles(F.substring(0,F.lastIndexOf('/'))||'/')},'بالا')));if(!CUR.length)box.append(h('div',{class:'empty'},'این پوشه فایل MP3 یا زیرپوشه‌ای ندارد.'));for(const it of CUR){const path=it.p||full(it.n);const row=h('div',{class:'item'},h('span',{class:'nm',dir:'auto'},(it.d?'📁 ':'🎵 ')+it.n,h('small',{},it.d?'پوشه':fmt(it.s))));const actions=h('details',{class:'file-menu'},h('summary',{'aria-label':'گزینه‌های فایل'},'⋮'),h('div',{class:'file-actions'}));const addAction=(label,fn,danger=false)=>actions.querySelector('.file-actions').append(h('button',{class:danger?'danger':'',onclick:async()=>{actions.open=false;await fn()}},label));if(it.d){row.querySelector('.nm').textContent='📁 '+it.n;row.append(h('button',{class:'primary',onclick:()=>loadFiles(path)},'باز'));addAction('تغییر نام',async()=>{const n=prompt('نام جدید پوشه:',it.n);if(n&&n.trim())await fileOp('/rename?path='+encodeURIComponent(path)+'&name='+encodeURIComponent(n.trim()))});addAction('حذف پوشه',async()=>{if(confirm('پوشه فقط در صورت خالی بودن حذف می‌شود. ادامه؟')){try{const r=await req('/rmdir?path='+encodeURIComponent(path));if(!r.ok)throw Error();await loadFiles(F)}catch(_){toast('پوشه حذف نشد؛ ابتدا محتویات آن را جابه‌جا یا حذف کنید',true)}}},true)}else{const pl=h('button',{class:'play-file', 'aria-label':'پخش فایل',onclick:()=>act('/playfile?i='+it.i)},'<svg viewBox="0 0 24 24"><path d="M7 4 20 12 7 20z"/></svg>');pl.innerHTML='<svg viewBox="0 0 24 24"><path d="M7 4 20 12 7 20z"/></svg>';if(!(it.i>=0))pl.disabled=true;row.append(pl);addAction('پخش',async()=>act('/playfile?i='+it.i));addAction('تغییر نام',async()=>{const n=prompt('نام جدید (بدون پسوند):',it.n.replace(/\.mp3$/i,''));if(n)await fileOp('/rename?path='+encodeURIComponent(path)+'&name='+encodeURIComponent(n))});addAction('انتقال به پوشه…',async()=>moveFileTo(path));addAction('دریافت فایل',async()=>GenDownload(path));addAction('حذف',async()=>del(it.n,path),true)}row.append(actions);box.append(row)}const c=$('#crumbs');c.replaceChildren(h('button',{onclick:()=>loadFiles('/')},'ریشه'));let acc='';F.split('/').filter(Boolean).forEach(s=>{acc+='/'+s;const p=acc;c.append(h('span',{},'›'),h('button',{onclick:()=>loadFiles(p)},s))})}catch(e){box.replaceChildren(h('div',{class:'empty'},'خواندن کارت حافظه ناموفق بود. اتصال یا کارت SD را بررسی کنید.'));toast('بارگذاری فهرست فایل ناموفق بود',true)}}
async function del(n,p){if(!confirm(`فایل «${n}» برای همیشه حذف شود؟`))return;try{const r=await req('/delete?path='+encodeURIComponent(p));if(!r.ok)throw Error('delete');await loadFiles(F);toast('درخواست حذف ارسال شد')}catch(e){toast('حذف ناموفق بود',true)}}
$('#refresh-files').addEventListener('click',()=>loadFiles());
$('#new-folder').addEventListener('click',async()=>{const name=prompt('نام پوشه جدید (فقط حروف، عدد، خط تیره یا زیرخط):');if(!name)return;try{const r=await req('/mkdir?name='+encodeURIComponent(name));if(!r.ok)throw Error();await loadFiles(F);toast('درخواست ساخت پوشه انجام شد')}catch(_){toast('ساخت پوشه ناموفق بود؛ نام یا کارت حافظه را بررسی کنید',true)}});
function sendUploadChunk(blob,name,offset,total){return new Promise((resolve,reject)=>{const fd=new FormData();fd.append('file',blob,name);const x=new XMLHttpRequest();x.open('POST','/upload?offset='+offset+'&total='+total+'&chunk='+blob.size);x.timeout=240000;x.onload=()=>{if(x.status>=200&&x.status<300)resolve();else reject(Error('HTTP '+x.status))};x.onerror=()=>reject(Error('network'));x.ontimeout=()=>reject(Error('timeout'));x.send(fd)})}
$('#up').addEventListener('submit',async e=>{e.preventDefault();const f=$('#upf').files[0];if(!f||busy)return;if(!/\.mp3$/i.test(f.name)){toast('فقط فایل MP3 پشتیبانی می‌شود',true);return}const pr=$('#prog'),chunkSize=16384;busy=true;pr.hidden=false;pr.value=0;let committed=false;try{for(let offset=0;offset<f.size;offset+=chunkSize){const blob=f.slice(offset,Math.min(f.size,offset+chunkSize));await sendUploadChunk(blob,f.name,offset,f.size);pr.value=Math.round((offset+blob.size)*100/f.size)}const finish=await fetch('/upload-finish?total='+f.size,{method:'POST',cache:'no-store'});if(!finish.ok)throw Error('finish '+finish.status);committed=true;await loadFiles(F);const ok=CUR.some(i=>i.n===f.name);toast(ok?'بارگذاری انجام شد':'فایل روی کارت تأیید نشد؛ نام یا فضای کارت را بررسی کنید',!ok);$('#up').reset()}catch(err){try{await fetch('/upload-cancel',{method:'POST',cache:'no-store'})}catch(_){}toast('بارگذاری کامل نشد؛ '+(err.message||'خطا'),true)}finally{busy=false;pr.hidden=true;if(!committed)pr.value=0}});
function renderQuickRelays(){const box=$('#quickRelays');if(!box)return;box.replaceChildren();const mask=Number(S&&S.relayMask)||0;RELAY_NAMES.forEach((name,i)=>{const b=h('button',{type:'button',class:(mask&(1<<i))?'on':'',title:name,'aria-pressed':(mask&(1<<i))?'true':'false','data-quick-relay':String(i)},name);box.append(b)})}
async function loadRelayNames(){try{const r=await req('/api/relay-names');if(!r.ok)throw Error();const names=await r.json();RELAY_NAMES=Array.from({length:8},(_,i)=>names[i]||('رله '+(i+1)));$$('#relaynames input').forEach((el,i)=>el.value=RELAY_NAMES[i]);RELAY_NAMES.forEach((name,i)=>{const label=$('#relayLabel'+i);if(label)label.textContent=name});renderQuickRelays()}catch(e){renderQuickRelays()}}
document.addEventListener('click',e=>{document.querySelectorAll('details[open]').forEach(d=>{if(!d.contains(e.target))d.open=false});const opened=e.target.closest('details');if(opened&&opened.open)document.querySelectorAll('details[open]').forEach(d=>{if(d!==opened)d.open=false})});
async function loadAlarms(){try{const r=await req('/api/alarms');alOK=r.ok;AL=r.ok?await r.json():[]}catch(e){alOK=false;AL=[]}const b=$('#alban');b.textContent=alOK?'زمان‌بند فعال است.':'خطا در دریافت زمان‌بند';const box=$('#allist');box.replaceChildren();if(!AL.length){box.append(h('div',{class:'empty'},'هنوز زنگی ثبت نشده است.'));return}for(const a of AL){const info=`${a.date||a.schedule||'برنامه تکرارشونده'} · ${a.file||'بدون فایل صوتی'}${a.relayMask?' · رله تا '+(a.endTime||'—'):''} · تکرار ${a.repeat||1}`;const menu=h('details',{class:'alarm-menu'},h('summary',{'aria-label':'گزینه‌های زنگ'},'⋮'),h('div',{class:'alarm-actions'},h('button',{onclick:()=>{menu.open=false;const f=$('#alarmform');f.elements.alarmName.value=a.name;f.elements.alarmTime.value=a.time;f.elements.alarmFile.value=a.file||'';f.elements.relayEndTime.value=a.endTime||'';f.elements.alarmRepeat.value=a.repeat||1;f.elements.alarmGain.value=Math.round((Number(a.gain)||0)*100);f.elements.alarmEnabled.checked=!!a.enabled;f.elements.schedule.value=a.date?'once':(Number(a.days)===127?'daily':Number(a.days)===31?'workdays':Number(a.days)===96?'weekend':'custom');f.elements.alarmDate.value=a.date||'';for(let i=0;i<8;i++)f.elements['r'+i].checked=(Number(a.relayMask||0)&(1<<i))!==0;for(let i=0;i<7;i++)f.elements['d'+i].checked=(Number(a.days||0)&(1<<i))!==0;$('#datefield').hidden=f.elements.schedule.value!=='once';$('#customdays').hidden=f.elements.schedule.value!=='custom';let hid=f.querySelector('[name=editId]');if(!hid){hid=h('input',{type:'hidden',name:'editId'});f.append(hid)}hid.value=a.id;f.querySelector('button[type=submit]').textContent='ذخیره ویرایش';location.hash='#alarms';f.scrollIntoView({behavior:'smooth'});}},'ویرایش'),h('button',{onclick:async()=>{menu.open=false;const n=prompt('نام جدید زنگ:',a.name);if(n&&n.trim()){const r=await req('/alarm/rename',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body:'id='+encodeURIComponent(a.id)+'&name='+encodeURIComponent(n.trim())});if(!r.ok)toast('تغییر نام زنگ انجام نشد',true);await loadAlarms()}}},'تغییر نام'),h('button',{onclick:async()=>{menu.open=false;const r=await req('/alarm/toggle',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body:'id='+encodeURIComponent(a.id)});if(!r.ok)toast('تغییر وضعیت زنگ انجام نشد',true);await loadAlarms()}},a.enabled?'خاموش‌کردن':'روشن‌کردن'),h('button',{class:'danger',onclick:async()=>{menu.open=false;if(confirm('زنگ حذف شود؟')){const r=await req('/alarm/delete',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body:'id='+encodeURIComponent(a.id)});if(!r.ok)toast('حذف زنگ انجام نشد',true);await loadAlarms()}}},'حذف')));const row=h('div',{class:'item'},h('span',{class:'nm'},`${a.name}`,h('small',{},`${a.date||a.schedule||''} · ساعت ${a.time} · ${info}`)),h('span',{class:'pill '+(a.enabled?'ok':'bad')},a.enabled?'فعال':'خاموش'),menu);row.dataset.alarmId=String(a.id);box.append(row)}}
$('#schedule').addEventListener('change',()=>{$('#datefield').hidden=$('#schedule').value!=='once';$('#customdays').hidden=$('#schedule').value!=='custom'});
if($('#clockdt')&&!$('#clockdt').value){const d=new Date();const z=n=>String(n).padStart(2,'0');$('#clockdt').value=d.getFullYear()+'-'+z(d.getMonth()+1)+'-'+z(d.getDate())+'T'+z(d.getHours())+':'+z(d.getMinutes())}
$('#clockform').addEventListener('submit',async e=>{e.preventDefault();const body=new URLSearchParams(new FormData(e.target));try{const r=await req('/clock',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body});if(!r.ok)throw Error();toast('ساعت دستگاه تنظیم شد');await loadTime();await loadAlarms()}catch(_){toast('تنظیم ساعت ناموفق بود',true)}});
$('#relaynames').addEventListener('submit',async e=>{e.preventDefault();const body=new URLSearchParams(new FormData(e.target));try{const r=await req('/relay/names',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body});if(!r.ok)throw Error();toast('نام رله‌ها ذخیره شد')}catch(_){toast('ذخیره نام رله‌ها ناموفق بود',true)}});
$('#alarmform').addEventListener('submit',async e=>{e.preventDefault();const fd=new FormData(e.target);const editId=fd.get('editId');if(editId)fd.set('id',editId);const body=new URLSearchParams(fd);try{const r=await req(editId?'/alarm/edit':'/alarm/add',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body});if(!r.ok)throw Error();toast(editId?'تغییرات زنگ ذخیره شد':'زنگ ذخیره شد');e.target.reset();const hid=e.target.querySelector('[name=editId]');if(hid)hid.remove();e.target.querySelector('button[type=submit]').textContent='ذخیره زنگ';await loadAlarms();}catch(_){toast('ذخیره زنگ ناموفق بود',true)}});
async function loadAlarmFiles(){try{const r=await req('/api/mp3');if(!r.ok)throw Error();const files=await r.json(),s=$('#alarmFile');s.replaceChildren(h('option',{value:''},'بدون فایل صوتی'));for(const f of files)s.append(h('option',{value:f},f))}catch(_){$('#alarmFile').replaceChildren(h('option',{value:''},'فهرست فایل ناموفق'))}}
async function renderToday(){await Promise.all([loadTime(),loadAlarms()]);$('#tdate').textContent=tmText();const b=$('#tlist');b.replaceChildren();if(!TM||!alOK){b.append(h('div',{class:'banner'},'برای نمایش برنامه امروز، فریمور باید ساعت واقعی و APIهای /api/time و /api/alarms را ارائه کند. در نسخه فعلی برنامه نمونه ساخته نمی‌شود.'));return}const hm=('0'+TM.h).slice(-2)+':'+('0'+TM.i).slice(-2),ds=`${TM.y}-${('0'+TM.m).slice(-2)}-${('0'+TM.d).slice(-2)}`;const t=AL.filter(a=>a.date?a.date===ds:(Number(a.days||0)&(1<<TM.dow))!==0).sort((a,b)=>a.time.localeCompare(b.time));if(!t.length)b.append(h('div',{class:'empty'},'امروز برنامه‌ای ثبت نشده است.'));t.forEach(a=>{const menu=h('details',{class:'alarm-menu'},h('summary',{'aria-label':'گزینه‌های برنامه'},'⋮'),h('div',{class:'alarm-actions'},h('button',{onclick:async()=>{menu.open=false;location.hash='#alarms';await loadAlarms();const target=document.querySelector('[data-alarm-id="'+a.id+'"]');if(target){target.scrollIntoView({behavior:'smooth',block:'center'});target.classList.add('focus-alarm');setTimeout(()=>target.classList.remove('focus-alarm'),1800)}}},'برو به برنامه')));const row=h('div',{class:'item'},h('span',{class:'nm'},`${a.time} — ${a.name}`,h('small',{},a.file||'')),h('span',{class:'pill '+(a.enabled?'ok':'')},a.enabled?(a.time>hm?'پیش‌رو':'گذشته'):'غیرفعال'),menu);row.dataset.alarmId=String(a.id);b.append(row)})}
function renderSettings(){const dl=$('#sinfo');dl.replaceChildren();const row=(k,v)=>dl.append(h('dt',{},k),h('dd',{},v));row('آدرس محلی',location.host||'مستقیم');row('نام شبکه Wi-Fi',S&&S.ssid?S.ssid:'—');row('وضعیت اتصال',$('#conn').textContent);row('API وضعیت','/api/status');row('API فهرست فایل','/api/list');row('فهرست فعال',S?S.folder:'—');row('بلندی صدا',S?fa(S.volume)+'٪':'—');row('ساعت',tmText());row('کارت حافظه',S&&S.sdTotal!=null?`${fa(S.sdUsed)} / ${fa(S.sdTotal)} MB`:'نامشخص')}
const JOY_GESTURES=['حرکت به بالا','حرکت به پایین','حرکت به چپ','حرکت به راست','یک‌بار کلیک'];
const JOY_ACTIONS=[['off','غیرفعال'],['prev','آهنگ قبلی'],['next','آهنگ بعدی'],['voldown','کاهش صدا'],['volup','افزایش صدا'],['toggle','پخش / مکث'],['stop','توقف']];
let joyMapValues=['prev','next','voldown','volup','toggle'];

async function secPost(path,obj){return req(path,{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body:new URLSearchParams(obj)})}
async function secRefresh(){if(!localStorage.getItem('padh_admin_token')){$('#secPanel').hidden=true;return}try{let r=await req('/api/security/list');if(!r.ok)throw Error();let d=await r.json();$('#secPanel').hidden=false;$('#secSSID').value=d.ssid||'';$('#secWhite').checked=d.whiteOn;$('#secBlack').checked=d.blackOn;$('#secLists').replaceChildren();for(const [kind,arr] of [['white',d.white],['black',d.black]]){let box=h('div',{class:'item'},h('b',{},kind==='white'?'Whitelist':'Blacklist'));arr.forEach(mac=>box.append(h('span',{},mac),h('button',{type:'button',onclick:async()=>{await secPost('/api/security/mac',{mac,list:kind,action:'remove'});secRefresh()}},'حذف')));$('#secLists').append(box)}$('#secAdmins').replaceChildren();d.admins.forEach(mac=>$('#secAdmins').append(h('div',{class:'item'},mac,h('button',{type:'button',onclick:async()=>{await secPost('/api/security/admin/delete',{mac});secRefresh()}},'حذف مدیر'))));r=await req('/api/security/stations');if(r.ok){d=await r.json();$('#secConnected').replaceChildren();d.stations.forEach(x=>{let menu=h('details',{},h('summary',{},'⋮'),h('button',{type:'button',onclick:async()=>{await secPost('/api/security/mac',{mac:x.mac,list:'white',action:'add'});secRefresh()}},'افزودن به سفید'),h('button',{type:'button',onclick:async()=>{await secPost('/api/security/mac',{mac:x.mac,list:'black',action:'add'});secRefresh()}},'افزودن به سیاه'));$('#secConnected').append(h('div',{class:'item'},x.mac+' · '+(x.ip||'IP نامشخص')+(x.admin?' · مدیر':''),menu))})}}catch(e){localStorage.removeItem('padh_admin_token');$('#secPanel').hidden=true}}
$('#secLogin')?.addEventListener('click',async()=>{let mac=$('#secMacSelf').value,pw=$('#secPwLogin').value;try{let r=await secPost('/api/security/enroll',{mac,password:pw});if(!r.ok)r=await secPost('/api/security/login',{mac,password:pw});if(!r.ok)throw Error();let d=await r.json();if(d.token)localStorage.setItem('padh_admin_token',d.token);else{r=await secPost('/api/security/login',{mac,password:pw});if(!r.ok)throw Error();localStorage.setItem('padh_admin_token',(await r.json()).token)}secRefresh()}catch(e){toast('ورود یا ثبت مدیر ناموفق بود',true)}});
$('#secSaveWifi')?.addEventListener('click',async()=>{let r=await secPost('/api/security/wifi',{ssid:$('#secSSID').value,password:$('#secWifiPw').value});if(!r.ok)toast('ذخیره شبکه ناموفق بود',true);else toast('اطلاعات ذخیره شد؛ شبکه مجدداً راه‌اندازی می‌شود')});
$('#secWhite')?.addEventListener('change',async e=>{if(e.target.checked)$('#secBlack').checked=false;let r=await secPost('/api/security/filter',{mode:'white',enabled:e.target.checked?'1':'0'});if(!r.ok)toast('Whitelist بدون MAC مجاز فعال نمی‌شود',true);secRefresh()});
$('#secBlack')?.addEventListener('change',async e=>{if(e.target.checked)$('#secWhite').checked=false;let r=await secPost('/api/security/filter',{mode:'black',enabled:e.target.checked?'1':'0'});if(!r.ok)toast('تغییر فیلتر ناموفق بود',true);secRefresh()});
$('#secAdd')?.addEventListener('click',async()=>{let r=await secPost('/api/security/enroll',{mac:$('#secAddMac').value,password:$('#secPwLogin').value});if(!r.ok)toast('افزودن مدیر ناموفق بود',true);secRefresh()});
$('#secPublicReset')?.addEventListener('click',async()=>{if(!confirm('تمام مدیران و فهرست‌های فیلتر پاک شوند؟ تأیید نهایی روی TFT لازم است.'))return;let r=await secPost('/api/security/public-reset',{});if(!r.ok)toast('درخواست بازگردانی ناموفق بود',true);else toast('درخواست ارسال شد؛ روی نمایشگر دستگاه تأیید یا لغو کن')});
$('#secChange')?.addEventListener('click',async()=>{let r=await secPost('/api/security/password',{current:$('#secOld').value,next:$('#secNew').value,repeat:$('#secAgain').value});if(!r.ok)toast('تغییر رمز مدیران ناموفق بود',true);else toast('رمز مدیران تغییر کرد')});


function applySettingsUiLock(){const locked=localStorage.getItem("padh_settings_ui_lock")==="1";const c=$("#settingsUiLock");if(c)c.checked=locked;$("#settings")?.classList.toggle("settings-locked",locked);$("#settings")?.querySelectorAll("input,select,button,textarea").forEach(el=>{if(el.id!=="settingsUiLock")el.disabled=locked})}
$('#settingsUiLock')?.addEventListener('change',e=>{localStorage.setItem('padh_settings_ui_lock',e.target.checked?'1':'0');applySettingsUiLock()});

async function loadDisplaySettings(){try{const r=await req('/api/display');if(!r.ok)throw Error();const d=await r.json();$('#displayBrightness').value=d.brightness;$('#displayBrightnessValue').textContent=fa(Math.round(d.brightness*100/255))+'٪';$('#displayAlways').checked=!!d.always;$('#displayTimeout').value=String(d.timeout);$('#backGesture').value=String(d.back||0);$('#displayNote').textContent='بک‌لایت GPIO'+d.backPin+' فعال است؛ کنتراست مستقل پشتیبانی نمی‌شود.'}catch(_){$('#displayNote').textContent='خواندن تنظیمات نمایشگر ناموفق بود.'}}
$('#displayBrightness').addEventListener('input',e=>$('#displayBrightnessValue').textContent=fa(Math.round(Number(e.target.value)*100/255))+'٪');
$('#saveDisplay').addEventListener('click',async()=>{const body=new URLSearchParams({brightness:$('#displayBrightness').value,always:$('#displayAlways').checked?'1':'0',timeout:$('#displayTimeout').value,back:$('#backGesture').value});try{const r=await req('/api/display',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body});if(!r.ok)throw Error();toast('تنظیمات نمایشگر ذخیره شد');await loadDisplaySettings()}catch(_){toast('ذخیره تنظیمات نمایشگر ناموفق بود',true)}});
async function loadJoyMap(){try{const r=await req('/api/joystick');if(!r.ok)throw Error();const j=await r.json();if(Array.isArray(j.map)&&j.map.length===5)joyMapValues=j.map;renderJoyMap()}catch(_){renderJoyMap();toast('خواندن تنظیمات جوی‌استیک ناموفق بود',true)}}
function renderJoyMap(){const host=$('#joyMap');if(!host)return;host.replaceChildren();JOY_GESTURES.forEach((g,i)=>{const row=h('div',{class:'item'});row.append(h('span',{class:'nm'},g));const sel=h('select',{'aria-label':g});const used=joyMapValues.filter((v,n)=>n!==i&&v!=='off');JOY_ACTIONS.forEach(([v,label])=>{if(v==='off'||!used.includes(v)||joyMapValues[i]===v){const o=h('option',{value:v},label);if(joyMapValues[i]===v)o.selected=true;sel.append(o)}});sel.addEventListener('change',async()=>{const old=[...joyMapValues];joyMapValues[i]=sel.value;const body=new URLSearchParams();joyMapValues.forEach((v,n)=>body.set('g'+n,v));try{const r=await req('/api/joystick',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body});if(!r.ok)throw Error();toast('تنظیم جوی‌استیک در حافظه داخلی ESP32 ذخیره شد');renderJoyMap()}catch(_){joyMapValues=old;renderJoyMap();toast('ذخیره تنظیمات جوی‌استیک ناموفق بود',true)}});row.append(sel);host.append(row)});const relay=h('div',{class:'item'});relay.append(h('span',{class:'nm'},'چهار بار کلیک'));relay.append(h('strong',{},'ورود / خروج از صفحه رله‌ها'));host.append(relay)}


let seekTimer=null;const seekRequest=async p=>{try{const r=await req('/seek?p='+p);if(!r.ok)throw Error();toast('درخواست جابه‌جایی ارسال شد')}catch(_){toast('جابه‌جایی ناموفق بود؛ فایل ممکن است VBR باشد',true)}};$('#seekbar').addEventListener('change',e=>seekRequest(+e.target.value));$('#homeSeekbar').addEventListener('change',e=>seekRequest(+e.target.value));const SPEED_STEPS=[0.5,1,1.5,2];$('#homeSpeed').addEventListener('click',async()=>{const current=Number(S&&S.speed)||1;const next=SPEED_STEPS[(SPEED_STEPS.indexOf(current)+1+SPEED_STEPS.length)%SPEED_STEPS.length];try{const r=await req('/speed?x='+next);if(!r.ok)throw Error();if(S)S.speed=next;$('#homeSpeed').textContent=next+'×';toast('سرعت پخش: '+next+' برابر')}catch(_){toast('تغییر سرعت پخش انجام نشد',true)}});$('#quickRelays').addEventListener('click',async e=>{const b=e.target.closest('button[data-quick-relay]');if(!b||!S)return;const bit=1<<Number(b.dataset.quickRelay),mask=(Number(S.relayMask)||0)^bit,override=(Number(S.manualRelayOverrideMask)||0)|bit;b.disabled=true;try{const r=await req('/relay/manual?mask='+mask+'&override='+override);if(!r.ok)throw Error();S.manualRelayMask=mask;S.manualRelayOverrideMask=override;S.relayMask=mask;renderQuickRelays()}catch(_){toast('تغییر وضعیت رله ناموفق بود',true)}finally{b.disabled=false}});let eqSendTimer=null;async function sendEQ(){try{const r=await req('/eq?bass='+$('#eqbass').value+'&mid='+$('#eqmid').value+'&treble='+$('#eqtreble').value);if(!r.ok)throw Error()}catch(_){toast('اعمال زنده اکولایزر ناموفق بود',true)}}['eqbass','eqmid','eqtreble'].forEach(id=>$('#'+id).addEventListener('input',()=>{$('#eqbv').textContent=(+$('#eqbass').value>0?'+':'')+$('#eqbass').value+' dB';$('#eqmv').textContent=(+$('#eqmid').value>0?'+':'')+$('#eqmid').value+' dB';$('#eqtv').textContent=(+$('#eqtreble').value>0?'+':'')+$('#eqtreble').value+' dB';clearTimeout(eqSendTimer);eqSendTimer=setTimeout(sendEQ,180)}));$('#eqreset').addEventListener('click',async()=>{['eqbass','eqmid','eqtreble'].forEach(id=>$('#'+id).value=0);$('#eqbv').textContent=$('#eqmv').textContent=$('#eqtv').textContent='0 dB';await sendEQ()});$('#eqLock').addEventListener('change',e=>{window.eqLocked=e.target.checked;applySectionLocks()});
$('#reset').addEventListener('click',async()=>{if(!confirm('بلندی صدا روی ۲۵٪ و حالت پخش روی «یک‌بار» تنظیم شود؟'))return;await act('/volume?v=25');await act('/mode?m=once')});
function applySectionLocks(){[['seekEnable',['homeSeekbar','seekbar']],['volumeEnable',['vol','pvol']],['relayEnable',['quickRelays']],['eqLock',['eqbass','eqmid','eqtreble','eqreset']]].forEach(([id,ids])=>{const c=$('#'+id);ids.forEach(x=>{const e=$('#'+x);if(e){e.disabled=!!(c&&!c.checked);if(x==='quickRelays')e.classList.toggle('section-disabled',!!(c&&!c.checked));}})});}
['seekEnable','volumeEnable','relayEnable','eqLock'].forEach(id=>{const el=$('#'+id);if(el){const saved=localStorage.getItem('padhanis_'+id);if(saved!==null)el.checked=saved==='1';el.addEventListener('change',()=>{localStorage.setItem('padhanis_'+id,el.checked?'1':'0');applySectionLocks();});}});
function route(){page=(location.hash||'#home').slice(1);if(!$('#'+page))page='home';$$('.pg').forEach(s=>s.classList.toggle('on',s.id===page));$$('#tabs a').forEach(a=>{const on=a.getAttribute('href')==='#'+page;a.classList.toggle('on',on);if(on)a.setAttribute('aria-current','page');else a.removeAttribute('aria-current')});const names={home:'داشبورد',player:'پخش موسیقی',alarms:'زنگ‌ها و برنامه‌ها',files:'مدیریت کارت حافظه',today:'برنامه امروز',settings:'تنظیمات'};$('#pagetitle').textContent=names[page]||names.home;if(page==='home'){loadRelayNames()}else if(page==='alarms'){loadAlarms();loadAlarmFiles();loadTime();loadRelayNames()}else if(page==='player'){loadFiles()}else if(page==='files')loadFiles();else if(page==='today')renderToday();else if(page==='settings'){renderSettings();loadRelayNames();loadJoyMap();loadDisplaySettings();secRefresh();applySettingsUiLock()}}
addEventListener('hashchange',route);document.addEventListener('visibilitychange',()=>{if(!document.hidden)status()});setInterval(()=>{if(!busy&&!document.hidden)status()},4000);setInterval(()=>{if(!busy&&!document.hidden&&tmOK!==false)loadTime()},30000);(async()=>{await status();await loadTime();route()})();
</script>
</body>
</html>
)esp32html";

// ============================================================
// REDIRECT TO HOME
// ============================================================

void redirectHome()
{
  webServer.sendHeader(
    "Location",
    "/music",
    true
  );

  webServer.send(
    303,
    "text/plain",
    ""
  );
}

// ============================================================
// ROOT
// ============================================================

void addSecurityHeaders()
{
  webServer.sendHeader("X-Content-Type-Options", "nosniff");
  webServer.sendHeader("X-Frame-Options", "SAMEORIGIN");
  webServer.sendHeader("Referrer-Policy", "no-referrer");
  webServer.sendHeader("Permissions-Policy", "camera=(), microphone=(), geolocation=()");
  webServer.sendHeader("Cache-Control", "no-store, max-age=0");
}

void handleMusicRoot()
{
  Serial.println("[WEB] ROOT");
  addSecurityHeaders();
  webServer.send_P(200, "text/html; charset=utf-8", INDEX_HTML);
}

// ============================================================
// PLAY
// ============================================================

void handlePlay()
{
  AudioCommand c={}; c.type=AC_PLAY;
  if(!queueAudioCommand(c)) webNotice="فرمان پخش در صف قرار نگرفت؛ دوباره تلاش کنید.";
  redirectHome();
}


void handlePlayToggle()
{
  AudioCommand c={}; c.type=(playing && !paused)?AC_PAUSE:AC_PLAY;
  if(!queueAudioCommand(c)){webServer.send(503,"application/json","{\"ok\":false}");return;}
  webServer.send(202,"application/json","{\"ok\":true}");
}

// ============================================================
// PAUSE
// ============================================================

void handlePause()
{
  AudioCommand c={}; c.type=AC_PAUSE;
  if(!queueAudioCommand(c)) webNotice="فرمان مکث در صف قرار نگرفت.";
  redirectHome();
}

// ============================================================
// STOP
// ============================================================

void handleStop()
{
  AudioCommand c={}; c.type=AC_STOP;
  if(!queueAudioCommand(c)) webNotice="فرمان توقف در صف قرار نگرفت.";
  redirectHome();
}

// ============================================================
// NEXT
// ============================================================

void handleNext()
{
  AudioCommand c={}; c.type=AC_NEXT;
  if(!queueAudioCommand(c)) webNotice="فرمان آهنگ بعدی در صف قرار نگرفت.";
  redirectHome();
}

// ============================================================
// PREVIOUS
// ============================================================

void handlePrevious()
{
  AudioCommand c={}; c.type=AC_PREVIOUS;
  if(!queueAudioCommand(c)) webNotice="فرمان آهنگ قبلی در صف قرار نگرفت.";
  redirectHome();
}

// ============================================================
// PLAY FILE
// ============================================================

void handlePlayFile()
{
  if(!webServer.hasArg("i")){redirectHome();return;}
  int index=webServer.arg("i").toInt();
  if(index<0||index>=playlistCount){redirectHome();return;}
  AudioCommand c={}; c.type=AC_PLAY_INDEX; c.value=index;
  if(!queueAudioCommand(c)) webNotice="فرمان پخش فایل در صف قرار نگرفت.";
  redirectHome();
}

// ============================================================
// FOLDER
// ============================================================

void handleFolder()
{
  Serial.println("[WEB] FOLDER");

  if (!webServer.hasArg("path"))
  {
    redirectHome();
    return;
  }

  String path = normalizePath(
    webServer.arg("path")
  );

  Serial.print("[WEB] REQUESTED FOLDER: ");
  Serial.println(path);

  File dir = SD.open(path);

  if (!dir)
  {
    Serial.println("[WEB] FOLDER NOT FOUND");

    redirectHome();
    return;
  }

  if (!dir.isDirectory())
  {
    dir.close();

    Serial.println("[WEB] NOT DIRECTORY");

    redirectHome();
    return;
  }

  dir.close();

  // تغییر پوشه فقط فهرست انتخاب آهنگ‌های بعدی را عوض می‌کند؛
  // آهنگ فعلی تا پایان طبیعی خودش ادامه پیدا می‌کند.
  String playingPath = currentTrack;
  currentFolder = path;
  buildPlaylist();
  if (playingPath.length())
    for (int i = 0; i < playlistCount; ++i)
      if (playlist[i] == playingPath) { currentIndex = i; break; }

  Serial.print("[WEB] FOLDER OPENED: ");
  Serial.println(currentFolder);

  redirectHome();
}

// ============================================================
// MODE
// ============================================================

void handleMode()
{
  Serial.println("[WEB] MODE");

  if (!webServer.hasArg("m"))
  {
    redirectHome();
    return;
  }

  String m = webServer.arg("m");

  m.toLowerCase();

  if (m == "once")
  {
    playMode = MODE_ONCE;

    Serial.println("[PLAYER] MODE = ONCE");
  }
  else if (m == "repeat1")
  {
    playMode = MODE_REPEAT_ONE;

    Serial.println("[PLAYER] MODE = REPEAT ONE");
  }
  else if (m == "repeatall")
  {
    playMode = MODE_REPEAT_ALL;

    Serial.println("[PLAYER] MODE = REPEAT ALL");
  }
  else if (m == "shuffle")
  {
    playMode = MODE_SHUFFLE;

    Serial.println("[PLAYER] MODE = SHUFFLE");
  }

  redirectHome();
}

// ============================================================
// VOLUME
// ============================================================

bool requestVolume(float gain)
{
  gain=constrain(gain,0.0f,1.2f);
  float previous; portENTER_CRITICAL(&volumeTargetMux); previous=joystickVolumeTarget; joystickVolumeTarget=gain; portEXIT_CRITICAL(&volumeTargetMux);
  AudioCommand c={}; c.type=AC_SET_VOLUME; c.gain=gain;
  if(queueAudioCommand(c,10)) return true;
  portENTER_CRITICAL(&volumeTargetMux); joystickVolumeTarget=previous; portEXIT_CRITICAL(&volumeTargetMux);
  return false;
}

void handleVolume()
{
  Serial.println("[WEB] VOLUME REQUEST");

  if (!webServer.hasArg("v"))
  {
    redirectHome();
    return;
  }

  int value = webServer.arg("v").toInt();

  value = constrain(value, 0, 120);

  if(!requestVolume(value / 100.0f)){ webServer.send(503,"application/json","{\"ok\":false,\"reason\":\"audio-queue-full\"}"); return; }

  Serial.print("[WEB] VOLUME = ");
  Serial.print(value);
  Serial.println("%");

  redirectHome();
}

// ============================================================
// DELETE
// ============================================================

// حذف یک عضو از آرایه‌ی JSON بدون اسکن دوباره‌ی کارت SD.
void removeJsonObjectByToken(String& json, const String& token)
{
  int tokenPos = json.indexOf(token);
  if (tokenPos < 0) return;

  int objectStart = json.lastIndexOf('{', tokenPos);
  int objectEnd = json.indexOf('}', tokenPos);
  if (objectStart < 0 || objectEnd < objectStart) return;

  int removeStart = objectStart;
  int removeLength = objectEnd - objectStart + 1;

  if (removeStart > 0 && json.charAt(removeStart - 1) == ',')
  {
    --removeStart;
    ++removeLength;
  }
  else if (objectEnd + 1 < (int)json.length() && json.charAt(objectEnd + 1) == ',')
  {
    ++removeLength;
  }

  json.remove(removeStart, removeLength);
}

void removeJsonStringByToken(String& json, const String& token)
{
  int tokenPos = json.indexOf(token);
  if (tokenPos < 0) return;

  int removeStart = tokenPos;
  int removeLength = token.length();

  if (removeStart > 0 && json.charAt(removeStart - 1) == ',')
  {
    --removeStart;
    ++removeLength;
  }
  else if (removeStart + removeLength < (int)json.length() &&
           json.charAt(removeStart + removeLength) == ',')
  {
    ++removeLength;
  }

  json.remove(removeStart, removeLength);
}

void handleDelete()
{
  Serial.println("[WEB] DELETE");

  if (!webServer.hasArg("path"))
  {
    redirectHome();
    return;
  }

  String path = normalizePath(webServer.arg("path"));
  if (path == "/" || !safePath(path))
  {
    webServer.send(400, "text/plain; charset=utf-8", "Invalid path");
    return;
  }

  // بررسی اولیه فایل زیر قفل مشترک SD انجام می‌شود.
  if (sdMutex && xSemaphoreTake(sdMutex, pdMS_TO_TICKS(1500)) != pdTRUE)
  {
    webServer.send(503, "text/plain", "SD card is busy");
    return;
  }

  bool isRegularFile = false;
  if (SD.exists(path))
  {
    File target = SD.open(path, FILE_READ);
    if (target)
    {
      isRegularFile = !target.isDirectory();
      target.close();
    }
  }
  if (sdMutex) xSemaphoreGive(sdMutex);

  if (!isRegularFile)
  {
    webServer.send(400, "text/plain; charset=utf-8", "File required");
    return;
  }

  // اگر فایل در حال پخش است، ابتدا audioTask باید decoder و فایل را ببندد.
  // در این مرحله هیچ Mutex متعلق به Task دیگری آزاد نمی‌شود.
  if (path == currentTrack && (playing || paused))
  {
    if (!stopAudioForStorageOperation())
    {
      webServer.send(503, "text/plain", "Audio task did not stop in time");
      return;
    }
  }

  if (sdMutex && xSemaphoreTake(sdMutex, pdMS_TO_TICKS(2500)) != pdTRUE)
  {
    webServer.send(503, "text/plain", "SD card is busy");
    return;
  }

  // پس از توقف پخش، مسیر دوباره بررسی می‌شود تا در فاصله‌ی بین دو مرحله
  // وضعیت فایل تغییر نکرده باشد.
  bool ok = SD.exists(path) && SD.remove(path);
  if (ok)
  {
    // به‌جای اسکن کامل پوشه و کل کارت، فقط ورودی حذف‌شده از RAM پاک می‌شود.
    int removedIndex = -1;
    for (int i = 0; i < playlistCount; ++i)
    {
      if (playlist[i] == path)
      {
        removedIndex = i;
        for (int j = i; j < playlistCount - 1; ++j)
          playlist[j] = playlist[j + 1];
        --playlistCount;
        break;
      }
    }

    if (path == currentTrack)
      currentIndex = playlistCount > 0 ? min(max(removedIndex, 0), playlistCount - 1) : -1;
    else if (removedIndex >= 0 && removedIndex < currentIndex)
      --currentIndex;

    String objectToken = "\"p\":\"" + jsonEscape(path) + "\"";
    removeJsonObjectByToken(cachedCurrentFolderListJson, objectToken);

    String pathToken = "\"" + jsonEscape(path) + "\"";
    removeJsonStringByToken(cachedMp3PathsJson, pathToken);
  }

  if (sdMutex) xSemaphoreGive(sdMutex);

  if (!ok)
  {
    Serial.print("[WEB] DELETE FAILED: ");
    Serial.println(path);
    webServer.send(500, "text/plain; charset=utf-8", "Delete failed");
    return;
  }

  Serial.print("[WEB] DELETED: ");
  Serial.println(path);
  redirectHome();
}

// ============================================================
// UPLOAD
// ============================================================

// هنگام شروع آپلود، پخش به‌صورت ایمن متوقف می‌شود؛ در طول انتقال، SD
// فقط در اختیار آپلود است تا سرعت دریافت فایل بیشینه شود.

String uploadFinalPath;
String uploadTempPath;
String uploadBackupPath;
volatile bool uploadWriteFailed = false;
uint64_t uploadBytesWritten = 0;
uint32_t uploadTotalBytes = 0;
uint32_t uploadRequestOffset = 0;
uint32_t uploadRequestExpectedBytes = 0;
uint32_t uploadRequestBytesWritten = 0;
String uploadSessionFilename;

bool takeUploadSdLock()
{
  return !sdMutex || xSemaphoreTake(sdMutex, portMAX_DELAY) == pdTRUE;
}
void giveUploadSdLock()
{
  if (sdMutex) xSemaphoreGive(sdMutex);
}

void handleUploadChunk()
{
  HTTPUpload& upload = webServer.upload();

  if (upload.status == UPLOAD_FILE_START)
  {
    uploadRequestOffset = (uint32_t)strtoul(webServer.arg("offset").c_str(), nullptr, 10);
    uint32_t requestTotalBytes = (uint32_t)strtoul(webServer.arg("total").c_str(), nullptr, 10);
    uploadRequestExpectedBytes = (uint32_t)strtoul(webServer.arg("chunk").c_str(), nullptr, 10);
    uploadRequestBytesWritten = 0;

    String filename = getFileName(upload.filename);
    filename.trim();
    if (!isMP3(filename) || filename.length() < 5 ||
        filename.indexOf("..") >= 0 || filename.indexOf('/') >= 0 ||
        filename.indexOf('\\') >= 0 ||
        requestTotalBytes == 0 || uploadRequestExpectedBytes == 0 ||
        uploadRequestOffset > requestTotalBytes ||
        uploadRequestExpectedBytes > requestTotalBytes - uploadRequestOffset)
    {
      uploadWriteFailed = true;
      if (uploadRequestOffset == 0) uploadActive = false;
      webNotice = "بارگذاری رد شد؛ نام فایل یا اطلاعات قطعه معتبر نیست.";
      return;
    }

    if (uploadRequestOffset == 0)
    {
      // برای سرعت و جلوگیری از رقابت روی SD، قبل از ساخت فایل موقت
      // پخش را از طریق audioTask متوقف می‌کنیم؛ مالکیت decoder حفظ می‌شود.
      if (!stopAudioForStorageOperation())
      {
        uploadWriteFailed = true;
        uploadActive = false;
        webNotice = "توقف پخش برای شروع بارگذاری ناموفق بود؛ دوباره تلاش کنید.";
        Serial.println("[UPLOAD] AUDIO STOP FAILED");
        return;
      }

      uploadActive = true;
      uploadWriteFailed = false;
      uploadBytesWritten = 0;
      uploadTotalBytes = requestTotalBytes;
      uploadSessionFilename = filename;
      uploadFinalPath = currentFolder == "/" ? "/" + filename : currentFolder + "/" + filename;
      uploadTempPath = uploadFinalPath + ".uploading";
      uploadBackupPath = uploadFinalPath + ".previous";
      if (!safePath(uploadFinalPath) || !safePath(uploadTempPath) ||
          !safePath(uploadBackupPath))
      {
        uploadWriteFailed = true;
        uploadActive = false;
        webNotice = "مسیر فایل معتبر نیست.";
        return;
      }

      if (!takeUploadSdLock()) { uploadWriteFailed = true; uploadActive = false; return; }
      if (uploadFile) uploadFile.close();
      if (SD.exists(uploadTempPath)) SD.remove(uploadTempPath);
      uploadFile = SD.open(uploadTempPath, FILE_WRITE);
      giveUploadSdLock();
      if (!uploadFile)
      {
        uploadWriteFailed = true;
        uploadActive = false;
        webNotice = "ایجاد فایل موقت روی کارت حافظه ناموفق بود.";
        return;
      }
      Serial.printf("[UPLOAD] SESSION START: %s (%lu bytes)\n",
                    uploadFinalPath.c_str(), (unsigned long)uploadTotalBytes);
    }
    else
    {
      if (!uploadActive || uploadWriteFailed ||
          filename != uploadSessionFilename ||
          uploadRequestOffset != uploadBytesWritten ||
          requestTotalBytes != uploadTotalBytes || uploadTotalBytes == 0)
      {
        uploadWriteFailed = true;
        webNotice = "ترتیب قطعه‌های بارگذاری معتبر نیست.";
        return;
      }

      // هر درخواست HTTP فایل را مستقل باز می‌کند تا وضعیت File بین
      // درخواست‌های multipart باقی نماند.
      if (!takeUploadSdLock())
      {
        uploadWriteFailed = true;
        return;
      }
      if (uploadFile) uploadFile.close();
      uploadFile = SD.open(uploadTempPath, FILE_APPEND);
      giveUploadSdLock();
      if (!uploadFile || uploadFile.size() != uploadBytesWritten)
      {
        if (uploadFile) uploadFile.close();
        uploadWriteFailed = true;
        webNotice = "بازکردن فایل موقت برای ادامه بارگذاری ناموفق بود.";
      }
    }
  }
  else if (upload.status == UPLOAD_FILE_WRITE)
  {
    if (uploadWriteFailed || !uploadActive || !uploadFile)
    {
      uploadWriteFailed = true;
      return;
    }

    // پخش در تمام مدت آپلود متوقف است؛ بنابراین داده‌ی دریافتی را در
    // یک نوشتن پیوسته ذخیره می‌کنیم و تأخیر مصنوعی بین قطعه‌های 128 بایتی نداریم.
    if (!takeUploadSdLock())
    {
      uploadWriteFailed = true;
      return;
    }
    size_t written = uploadFile.write(upload.buf, upload.currentSize);
    giveUploadSdLock();

    if (written != upload.currentSize)
    {
      uploadWriteFailed = true;
      Serial.printf("[UPLOAD] WRITE ERROR: expected=%u actual=%u\n",
                    (unsigned)upload.currentSize, (unsigned)written);
      return;
    }
    uploadRequestBytesWritten += written;
    uploadBytesWritten += written;
  }
  else if (upload.status == UPLOAD_FILE_END)
  {
    if (!uploadFile) uploadWriteFailed = true;

    // هر درخواست HTTP با flush و close تمام می‌شود؛ درخواست بعدی با FILE_APPEND
    // ادامه می‌دهد تا handle باز بین درخواست‌ها باقی نماند.
    if (uploadFile && takeUploadSdLock())
    {
      uploadFile.flush();
      uploadFile.close();
      giveUploadSdLock();
    }
    else uploadWriteFailed = true;

    if (uploadRequestBytesWritten != uploadRequestExpectedBytes)
    {
      uploadWriteFailed = true;
      Serial.printf("[UPLOAD] CHUNK SIZE MISMATCH: expected=%lu actual=%lu\n",
                    (unsigned long)uploadRequestExpectedBytes,
                    (unsigned long)uploadRequestBytesWritten);
    }
  }
  else if (upload.status == UPLOAD_FILE_ABORTED)
  {
    if (uploadFile && takeUploadSdLock())
    {
      uploadFile.close();
      giveUploadSdLock();
    }
    uploadWriteFailed = true;
    Serial.println("[UPLOAD] CHUNK ABORTED");
  }
}

void handleUploadChunkDone()
{
  if (uploadWriteFailed || !uploadActive)
  {
    webServer.send(400, "application/json", "{\"ok\":false}");
    return;
  }
  String response = "{\"ok\":true,\"received\":" + String((unsigned long)uploadBytesWritten) + "}";
  webServer.send(200, "application/json", response);
}

void handleUploadFinish()
{
  uint32_t requestedTotal = (uint32_t)strtoul(webServer.arg("total").c_str(), nullptr, 10);
  if (!uploadActive || uploadWriteFailed || !requestedTotal ||
      requestedTotal != uploadTotalBytes || uploadBytesWritten != uploadTotalBytes)
  {
    webServer.send(400, "application/json", "{\"ok\":false,\"reason\":\"incomplete\"}");
    return;
  }

  if (!takeUploadSdLock())
  {
    webServer.send(503, "application/json", "{\"ok\":false}");
    return;
  }

  bool ok = false;
  if (uploadFile)
  {
    uploadFile.flush();
    uploadFile.close();
  }
  File verify = SD.open(uploadTempPath, FILE_READ);
  if (verify && !verify.isDirectory() && verify.size() == uploadTotalBytes)
  {
    verify.close();
    bool hadOriginal = SD.exists(uploadFinalPath);
    if (SD.exists(uploadBackupPath)) SD.remove(uploadBackupPath);
    if (!hadOriginal || SD.rename(uploadFinalPath, uploadBackupPath))
    {
      if (SD.rename(uploadTempPath, uploadFinalPath))
      {
        ok = true;
        if (SD.exists(uploadBackupPath)) SD.remove(uploadBackupPath);
      }
      else if (hadOriginal && SD.exists(uploadBackupPath))
      {
        SD.rename(uploadBackupPath, uploadFinalPath);
      }
    }
  }
  else if (verify) verify.close();

  if (!ok)
  {
    if (SD.exists(uploadTempPath)) SD.remove(uploadTempPath);
    if (SD.exists(uploadBackupPath) && !SD.exists(uploadFinalPath))
      SD.rename(uploadBackupPath, uploadFinalPath);
  }

  // عملیات فایل‌سیستم تمام شد؛ قفل را قبل از به‌روزرسانی فهرست‌های RAM آزاد کن.
  giveUploadSdLock();

  uploadActive = false;
  uploadWriteFailed = !ok;
  if (ok)
  {
    Serial.printf("[UPLOAD] READY: %s (%lu bytes)\n",
                  uploadFinalPath.c_str(), (unsigned long)uploadBytesWritten);
    webNotice = "بارگذاری فایل با موفقیت انجام شد.";

    // فقط حافظه‌های موقت به‌روزرسانی می‌شوند؛ اسکن بازگشتی کل کارت SD
    // در پایان آپلود حذف شده تا همان لحظه باعث مکث پخش نشود.
    String itemJson = "\"" + jsonEscape(uploadFinalPath) + "\"";
    if (cachedMp3PathsJson.indexOf(itemJson) < 0)
    {
      if (cachedMp3PathsJson == "[]") cachedMp3PathsJson = "[" + itemJson + "]";
      else
      {
        if (cachedMp3PathsJson.endsWith("]")) cachedMp3PathsJson.remove(cachedMp3PathsJson.length() - 1);
        cachedMp3PathsJson += "," + itemJson + "]";
      }
    }

    int slash = uploadFinalPath.lastIndexOf('/');
    String uploadedParent = slash <= 0 ? "/" : uploadFinalPath.substring(0, slash);
    if (uploadedParent == currentFolder)
    {
      // playlist بین controlTask و audioTask مشترک است؛ فقط تغییرات RAM
      // مربوط به playlist زیر Mutex انجام می‌شوند.
      if (sdMutex) xSemaphoreTake(sdMutex, portMAX_DELAY);

      bool existsInPlaylist = false;
      for (int i = 0; i < playlistCount; ++i)
        if (playlist[i] == uploadFinalPath) { existsInPlaylist = true; break; }

      if (!existsInPlaylist && playlistCount < MAX_PLAYLIST)
      {
        playlist[playlistCount++] = uploadFinalPath;
        sortPlaylist();
      }

      if (currentTrack.length())
        for (int i = 0; i < playlistCount; ++i)
          if (playlist[i] == currentTrack) { currentIndex = i; break; }

      int uploadedIndex = -1;
      for (int i = 0; i < playlistCount; ++i)
        if (playlist[i] == uploadFinalPath) { uploadedIndex = i; break; }

      if (sdMutex) xSemaphoreGive(sdMutex);

      String uploadedPathToken = "\"p\":\"" + jsonEscape(uploadFinalPath) + "\"";
      if (cachedCurrentFolderListJson.indexOf(uploadedPathToken) < 0)
      {
        if (cachedCurrentFolderListJson.length() > 2)
          cachedCurrentFolderListJson.remove(cachedCurrentFolderListJson.length() - 1);
        else
          cachedCurrentFolderListJson = "[";

        if (cachedCurrentFolderListJson.length() > 1)
          cachedCurrentFolderListJson += ",";
        cachedCurrentFolderListJson += "{\"n\":\"" + jsonEscape(getFileName(uploadFinalPath)) +
          "\",\"d\":false,\"s\":" + String(uploadTotalBytes) +
          ",\"i\":" + String(uploadedIndex) +
          ",\"p\":\"" + jsonEscape(uploadFinalPath) + "\"}]";
      }
    }
  }
  if (ok) webServer.send(200, "application/json", "{\"ok\":true}");
  else webServer.send(500, "application/json", "{\"ok\":false,\"reason\":\"sd_commit\"}");
}

void handleUploadCancel()
{
  if (takeUploadSdLock())
  {
    if (uploadFile) uploadFile.close();
    if (uploadTempPath.length() && SD.exists(uploadTempPath)) SD.remove(uploadTempPath);
    if (uploadBackupPath.length() && SD.exists(uploadBackupPath) &&
        !SD.exists(uploadFinalPath))
      SD.rename(uploadBackupPath, uploadFinalPath);
    giveUploadSdLock();
  }
  uploadActive = false;
  uploadWriteFailed = true;
  webNotice = "بارگذاری لغو شد؛ فایل موقت پاک‌سازی شد.";
  webServer.send(200, "application/json", "{\"ok\":true}");
}



// ============================================================
// UPLOAD RESPONSE
// ============================================================



void handleClockPost()
{
  int y,mo,d,h,mi,sec;
  if (!parseDateTimeInput(webServer.arg("dt"),y,mo,d,h,mi,sec))
  {
    webServer.send(400,"text/plain; charset=utf-8","Invalid date/time. Go back and try again.");
    return;
  }
  DateTime dt(y,mo,d,h,mi,sec);
  if (rtcAvailable) rtc.adjust(dt);
  setSystemClockFromDateTime(dt);
  Serial.printf("[CLOCK] Set to %04d-%02d-%02d %02d:%02d:%02d (%s)\n",y,mo,d,h,mi,sec,rtcAvailable?"DS3231":"system-only");
  webNotice = rtcAvailable ? "Clock updated and saved to DS3231." : "Clock updated for this power session only; DS3231 was not detected.";
  redirectHome();
}

void handleAlarmAdd()
{
  if (uploadActive) { redirectHome(); return; }
  bool editing=webServer.hasArg("id"); int editIndex=editing?findAlarmIndex((uint32_t)webServer.arg("id").toInt()):-1;
  if(editing&&editIndex<0){webServer.send(404,"application/json","{\"ok\":false}");return;}
  if (!editing && alarmCount >= MAX_ALARMS) { Serial.println("[ALARM] Maximum alarm count reached"); webNotice="Alarm limit reached (24). Delete an old alarm first."; redirectHome(); return; }

  AlarmItem a; if(editing)a=alarms[editIndex];
  a.id=editing?a.id:nextAlarmId;
  a.name=webServer.arg("alarmName"); a.name.trim(); if(a.name.length()>48)a.name=a.name.substring(0,48);
  a.time=webServer.arg("alarmTime");
  String requestedFile=webServer.arg("alarmFile"); requestedFile.trim();
  a.file=requestedFile.length()?normalizePath(requestedFile):String("");
  a.endTime=webServer.arg("relayEndTime"); a.endTime.trim();
  a.relayMask=0;
  for(int ri=0;ri<8;++ri){String rk="r"+String(ri);if(webServer.hasArg(rk.c_str()))a.relayMask|=(1U<<ri);}
  String schedule=webServer.arg("schedule"); schedule.toLowerCase();
  a.date=webServer.arg("alarmDate"); a.date.trim();
  a.daysMask=0;
  if(schedule=="daily")a.daysMask=127;
  else if(schedule=="workdays")a.daysMask=31;
  else if(schedule=="weekend")a.daysMask=96;
  else if(schedule=="custom"){for(int d=0;d<7;++d){String k="d"+String(d);if(webServer.hasArg(k.c_str()))a.daysMask|=(1U<<d);}}
  else if(schedule=="once"){a.daysMask=0;if(!validDateString(a.date)){Serial.println("[ALARM] Invalid one-time date");webNotice="Choose a valid date for a one-time alarm.";redirectHome();return;}}
  else {webNotice="Invalid alarm schedule.";redirectHome();return;}
  a.repeatCount=(uint8_t)webServer.arg("alarmRepeat").toInt();
  float gainPercent=webServer.arg("alarmGain").toFloat(); if(!isfinite(gainPercent))gainPercent=0; gainPercent=constrain(gainPercent,0.0f,120.0f); a.gain=gainPercent/100.0f;
  a.enabled=webServer.hasArg("alarmEnabled");
  if(!editing)a.lastFired="";

  if(!validAlarmRecord(a)) { webNotice="برنامه ذخیره نشد؛ ساعت‌ها، فایل صوتی و بازه رله را بررسی کنید.";redirectHome();return; }
  if(a.file.length())
  {
    if(!SD.exists(a.file)){webNotice="فایل صوتی انتخاب‌شده وجود ندارد.";redirectHome();return;}
    File f=SD.open(a.file,FILE_READ); bool isFile=f&&!f.isDirectory();if(f)f.close();
    if(!isFile){webNotice="مسیر انتخاب‌شده فایل MP3 نیست.";redirectHome();return;}
  }
  for(int i=0;i<alarmCount;++i)if((!editing||i!=editIndex)&&a.file.length()&&alarms[i].file.length()&&alarms[i].enabled&&a.enabled&&schedulesOverlap(a,alarms[i])){Serial.println("[ALARM] Conflict: another enabled alarm has the same time");webNotice="An enabled alarm already uses this time on an overlapping day/date. Change its time or days.";redirectHome();return;}
  if(alarmMutex)xSemaphoreTake(alarmMutex,portMAX_DELAY);
  AlarmItem oldAlarm; if(editing)oldAlarm=alarms[editIndex]; if(editing)alarms[editIndex]=a;else alarms[alarmCount++]=a;
  if(!saveAlarmsToSD()){if(editing)alarms[editIndex]=oldAlarm;else --alarmCount;if(alarmMutex)xSemaphoreGive(alarmMutex);Serial.println("[ALARM] Could not save to SD card");webNotice="Could not save the alarm to the SD card. Check the card.";redirectHome();return;}
  if(alarmMutex)xSemaphoreGive(alarmMutex);
  if(!editing){++nextAlarmId;if(!nextAlarmId)nextAlarmId=1;}
  Serial.printf("[ALARM] %s id=%lu at %s\n",editing?"Updated":"Added",(unsigned long)a.id,a.time.c_str());
  webNotice=editing?"Alarm updated.":"Alarm saved successfully.";
  redirectHome();
}

void handleAlarmDelete()
{
  uint32_t id=(uint32_t)webServer.arg("id").toInt();int ix=findAlarmIndex(id);
  if(ix<0){redirectHome();return;}
  if(alarmPlaybackActive&&activeAlarmId==id){AudioCommand c={};c.type=AC_STOP;queueAudioCommand(c);}
  if(alarmMutex)xSemaphoreTake(alarmMutex,portMAX_DELAY);
  AlarmItem removed=alarms[ix];
  for(int i=ix;i<alarmCount-1;++i)alarms[i]=alarms[i+1];--alarmCount;
  if(!saveAlarmsToSD()){for(int i=alarmCount;i>ix;--i)alarms[i]=alarms[i-1];alarms[ix]=removed;++alarmCount;Serial.println("[ALARM] Delete save failed");webNotice="Could not save the deletion to SD card.";}else webNotice="Alarm deleted.";
  if(alarmMutex)xSemaphoreGive(alarmMutex);
  redirectHome();
}

void handleAlarmToggle()
{
  uint32_t id=(uint32_t)webServer.arg("id").toInt();int ix=findAlarmIndex(id);
  if(ix<0){redirectHome();return;}
  if(alarmMutex)xSemaphoreTake(alarmMutex,portMAX_DELAY);
  bool old=alarms[ix].enabled;alarms[ix].enabled=!old;
  if(alarms[ix].enabled){for(int i=0;i<alarmCount;++i){if(i!=ix&&alarms[ix].file.length()&&alarms[i].file.length()&&alarms[i].enabled&&schedulesOverlap(alarms[ix],alarms[i])){alarms[ix].enabled=old;Serial.println("[ALARM] Cannot enable: schedule conflict");webNotice="Cannot enable: another enabled audio alarm has the same time on an overlapping day/date.";if(alarmMutex)xSemaphoreGive(alarmMutex);redirectHome();return;}}}
  if(!saveAlarmsToSD()){alarms[ix].enabled=old;Serial.println("[ALARM] Toggle save failed");webNotice="Could not save this alarm change to SD card.";}else webNotice=alarms[ix].enabled?"Alarm enabled.":"Alarm disabled.";
  if(alarmMutex)xSemaphoreGive(alarmMutex);
  redirectHome();
}

// ============================================================
// 404
// ============================================================


void saveEQSettings(){if(SD.exists("/eq.cfg"))SD.remove("/eq.cfg");File f=SD.open("/eq.cfg",FILE_WRITE);if(!f)return;f.printf("%.1f,%.1f,%.1f,%d\n",eqBass,eqMid,eqTreble,eqEnabled?1:0);f.close();}
void loadEQSettings(){File f=SD.open("/eq.cfg",FILE_READ);if(!f)return;String line=f.readStringUntil('\n');f.close();int a=line.indexOf(',');int b=line.indexOf(',',a+1);if(a<0||b<0)return;eqBass=constrain(line.substring(0,a).toFloat(),-12.0f,12.0f);eqMid=constrain(line.substring(a+1,b).toFloat(),-12.0f,12.0f);eqTreble=constrain(line.substring(b+1).toFloat(),-12.0f,12.0f);requestedBass=eqBass;requestedMid=eqMid;requestedTreble=eqTreble;int c=line.indexOf(',',b+1);if(c>=0)eqEnabled=(line.substring(c+1).toInt()!=0);}

// Apply EQ settings only in the main loop, like gain changes.
void handleEQ(){
  if(webServer.hasArg("bass")) requestedBass=constrain(webServer.arg("bass").toFloat(),-12.0f,12.0f);
  if(webServer.hasArg("mid")) requestedMid=constrain(webServer.arg("mid").toFloat(),-12.0f,12.0f);
  if(webServer.hasArg("treble")) requestedTreble=constrain(webServer.arg("treble").toFloat(),-12.0f,12.0f);
  if(webServer.hasArg("enabled")) eqEnabled=(webServer.arg("enabled")=="1");
  eqChangePending=true; webServer.send(202,"text/plain","EQ queued");
}
void handleSeek(){
  if(!webServer.hasArg("p") || currentTrack.length()==0){webServer.send(400,"text/plain","No track/position");return;}
  int pct=constrain(webServer.arg("p").toInt(),0,100); String path=currentTrack;
  File f=SD.open(path); if(!f){webServer.send(404,"text/plain","Track missing");return;} uint32_t size=f.size(); f.close();
  uint32_t bytePos=(uint32_t)(((uint64_t)size*pct)/100ULL);
  AudioCommand c={}; c.type=AC_SEEK; c.bytePosition=bytePos;
  snprintf(c.path,sizeof(c.path),"%s",path.c_str());
  if(!queueAudioCommand(c)) webServer.send(503,"text/plain","Audio command queue full");
  else webServer.send(202,"text/plain","Seek queued");
}

void handlePlaybackSpeed()
{
  if(!webServer.hasArg("x")){webServer.send(400,"application/json","{\"ok\":false}");return;}
  float x=webServer.arg("x").toFloat();
  const float allowed[]={0.5f,1.0f,1.5f,2.0f};
  bool valid=false;for(float v:allowed)if(fabsf(x-v)<0.01f){x=v;valid=true;break;}
  if(!valid){webServer.send(400,"application/json","{\"ok\":false}");return;}
  requestedPlaybackSpeed=x;playbackSpeedChangePending=true;
  webServer.send(202,"application/json","{\"ok\":true}");
}

void handleManualRelay()
{
  if(!webServer.hasArg("mask")){webServer.send(400,"application/json","{\"ok\":false}");return;}
  if(!webServer.hasArg("override")){webServer.send(400,"application/json","{\"ok\":false}");return;}
  int value=webServer.arg("mask").toInt();
  int overrideValue=webServer.arg("override").toInt();
  if(value<0||value>255||overrideValue<0||overrideValue>255){webServer.send(400,"application/json","{\"ok\":false}");return;}
  manualRelayMask=(uint8_t)value;
  manualRelayOverrideMask=(uint8_t)overrideValue;
  webServer.send(202,"application/json","{\"ok\":true}");
}

void handleApiDisplaySettings(){
  if(webServer.method()==HTTP_POST){uint8_t oldB=displayBrightness;bool oldA=displayAlwaysOn;uint16_t oldT=displayTimeoutMinutes;uint8_t oldBack=tftBackGesture;
    if(webServer.hasArg("brightness"))displayBrightness=constrain(webServer.arg("brightness").toInt(),5,255);
    if(webServer.hasArg("always"))displayAlwaysOn=(webServer.arg("always")=="1");
    if(webServer.hasArg("timeout"))displayTimeoutMinutes=constrain(webServer.arg("timeout").toInt(),1,120);
    if(webServer.hasArg("back"))tftBackGesture=constrain(webServer.arg("back").toInt(),0,1);
    if(!saveDisplaySettings()){displayBrightness=oldB;displayAlwaysOn=oldA;displayTimeoutMinutes=oldT;tftBackGesture=oldBack;webServer.send(500,"application/json","{\"ok\":false}");return;}
    displayWebUpdatePending=true;
  }
  String j="{\"ok\":true,\"brightness\":"+String(displayBrightness)+",\"always\":"+String(displayAlwaysOn?"true":"false")+",\"timeout\":"+String(displayTimeoutMinutes)+",\"back\":"+String(tftBackGesture)+",\"contrastSupported\":false,\"backPin\":"+String(TFT_BL_PIN)+"}";
  webServer.sendHeader("Cache-Control","no-store");webServer.send(200,"application/json; charset=utf-8",j);
}

void handleApiStatus()
{
  String j = "{\"playing\":" + String(playing ? "true" : "false") +
    ",\"paused\":" + String(paused ? "true" : "false") +
    ",\"track\":\"" + jsonEscape(getFileName(currentTrack)) + "\"" +
    ",\"folder\":\"" + jsonEscape(currentFolder) + "\"" +
    ",\"index\":" + String(currentIndex) +
    ",\"count\":" + String(playlistCount) +
    ",\"mode\":" + String((int)playMode) +
    ",\"volume\":" + String((int)round(volumeGain * 100.0f)) +
    ",\"positionMs\":" + String((uint32_t)(seekBaseMs + ((playing && !paused) ? (uint32_t)((millis()-trackStartedMs)*playbackSpeed) : 0))) +
    ",\"durationMs\":" + String(trackDurationMs) +
    ",\"speed\":" + String(playbackSpeed,1) +
    ",\"manualRelayMask\":" + String((unsigned)manualRelayMask) +
    ",\"manualRelayOverrideMask\":" + String((unsigned)manualRelayOverrideMask) +
    ",\"relayMask\":" + String((unsigned)relayEffectiveMask) +
    ",\"bass\":" + String(eqBass,1) + ",\"mid\":" + String(eqMid,1) + ",\"treble\":" + String(eqTreble,1) + ",\"eqEnabled\":" + String(eqEnabled ? "true" : "false") +
    ",\"ssid\":\"" + jsonEscape(wifiSsid) + "\"" +
    ",\"upload\":" + String(uploadActive ? "true" : "false") +
    ",\"sdTotal\":" + String(sdTotalMiBCached) +
    ",\"sdUsed\":" + String(sdUsedMiBCached) + "}";
  webServer.sendHeader("Cache-Control", "no-store");
  webServer.send(200, "application/json; charset=utf-8", j);
}

void handleApiList()
{
  webServer.sendHeader("Cache-Control", "no-store");
  webServer.send(200, "application/json; charset=utf-8", cachedCurrentFolderListJson);
}



void handleApiTime()
{
  struct tm t;
  if (!getClockFields(t)) { webServer.send(503,"application/json","{\"ok\":false}"); return; }
  char b[180];
  snprintf(b,sizeof(b),"{\"y\":%d,\"m\":%d,\"d\":%d,\"h\":%d,\"i\":%d,\"s\":%d,\"dow\":%d}",t.tm_year+1900,t.tm_mon+1,t.tm_mday,t.tm_hour,t.tm_min,t.tm_sec,(t.tm_wday+1)%7);
  webServer.sendHeader("Cache-Control","no-store"); webServer.send(200,"application/json",b);
}

void handleApiAlarms()
{
  String j="[";
  for(int i=0;i<alarmCount;++i){const AlarmItem& a=alarms[i]; if(i)j+=",";
    j+="{\"id\":"+String(a.id)+",\"name\":\""+jsonEscape(a.name)+"\",\"time\":\""+jsonEscape(a.time)+"\",\"file\":\""+jsonEscape(a.file)+"\",\"enabled\":"+String(a.enabled?"true":"false")+",\"date\":\""+jsonEscape(a.date)+"\",\"schedule\":\""+jsonEscape(alarmScheduleText(a))+"\",\"days\":"+String(a.daysMask)+",\"repeat\":"+String(a.repeatCount)+",\"gain\":"+String(a.gain,2)+",\"endTime\":\""+jsonEscape(a.endTime)+"\",\"relayMask\":"+String(a.relayMask)+"}";
  }
  j+="]"; webServer.sendHeader("Cache-Control","no-store"); webServer.send(200,"application/json; charset=utf-8",j);
}

void appendMp3PathsJson(String& out, const String& folder, int depth, bool& first)
{
  if(depth>5)return; File dir=SD.open(folder); if(!dir||!dir.isDirectory()){if(dir)dir.close();return;}
  File e; while((e=dir.openNextFile())){String n=getFileName(e.name());bool isDir=e.isDirectory();String p=(folder=="/")?"/"+n:folder+"/"+n;e.close();if(n.indexOf("..")>=0||n.endsWith(".tmp"))continue;if(isDir)appendMp3PathsJson(out,p,depth+1,first);else if(isMP3(n)&&safePath(p)){if(!first)out+=",";first=false;out+="\""+jsonEscape(p)+"\"";}}dir.close();
}

// Recursive SD enumeration happens at boot and after file mutations, not
// while the user is simply opening the alarms tab.
void rebuildMp3PathsCache()
{
  if(!sdReady){cachedMp3PathsJson="[]";return;}
  String j="[";
  bool first=true;
  appendMp3PathsJson(j,"/",0,first);
  j+="]";
  cachedMp3PathsJson=j;
}
void handleApiMp3()
{
  webServer.send(200,"application/json; charset=utf-8",cachedMp3PathsJson);
}
void appendAllPathsJson(String& out,const String& folder,int depth,bool& first){
  if(depth>7)return;File dir=SD.open(folder);if(!dir||!dir.isDirectory()){if(dir)dir.close();return;}File e;
  while((e=dir.openNextFile())){String n=getFileName(e.name());bool isDir=e.isDirectory();e.close();if(n.indexOf("..")>=0||n.endsWith(".tmp"))continue;String path=folder=="/"?"/"+n:folder+"/"+n;if(!safePath(path))continue;if(isDir)appendAllPathsJson(out,path,depth+1,first);else{if(!first)out+=",";first=false;out+="\""+jsonEscape(path)+"\"";}}
  dir.close();
}
void handleApiAllFiles(){String j="[";bool first=true;appendAllPathsJson(j,"/",0,first);j+="]";webServer.sendHeader("Cache-Control","no-store");webServer.send(200,"application/json; charset=utf-8",j);}
void handleApiAllFilesLocked(){if(sdMutex)xSemaphoreTake(sdMutex,portMAX_DELAY);handleApiAllFiles();if(sdMutex)xSemaphoreGive(sdMutex);}

bool validFolderName(String n)
{
  n.trim(); if(!n.length()||n.length()>32||n=="."||n=="..")return false;
  for(size_t i=0;i<n.length();++i){char c=n[i];if(!((c>='a'&&c<='z')||(c>='A'&&c<='Z')||(c>='0'&&c<='9')||c=='-'||c=='_'))return false;}
  return true;
}
void handleMakeFolder()
{
  String n=webServer.arg("name");n.trim();
  if(!validFolderName(n)){webServer.send(400,"text/plain","Invalid folder name");return;}
  String path=(currentFolder=="/")?"/"+n:currentFolder+"/"+n;
  if(SD.exists(path)){webServer.send(409,"text/plain","Already exists");return;}
  if(!SD.mkdir(path)){webServer.send(500,"text/plain","mkdir failed");return;}
  buildPlaylist();rebuildMp3PathsCache();webServer.send(200,"text/plain","OK");
}
void handleRemoveFolder()
{
  String path=webServer.arg("path");path=normalizePath(path);
  if(path=="/"||path.indexOf("..")>=0||path.indexOf('/')<0||!SD.exists(path)){webServer.send(400,"text/plain","Invalid path");return;}
  File d=SD.open(path);if(!d||!d.isDirectory()){if(d)d.close();webServer.send(400,"text/plain","Not a directory");return;}
  File e=d.openNextFile();if(e){e.close();d.close();webServer.send(409,"text/plain","Directory not empty");return;}d.close();
  if(!SD.rmdir(path)){webServer.send(500,"text/plain","rmdir failed");return;}
  if(currentFolder==path)currentFolder="/";buildPlaylist();rebuildMp3PathsCache();webServer.send(200,"text/plain","OK");
}

bool validFolderName(String n);
bool isDirectoryPath(const String& path);
bool copyTree(const String& src,const String& dst,int depth=0){
  if(depth>8 || !safePath(src)||!safePath(dst)||SD.exists(dst))return false;
  File in=SD.open(src); if(!in)return false; bool isDir=in.isDirectory();
  if(!isDir){in.close();in=SD.open(src,FILE_READ);File out=SD.open(dst,FILE_WRITE);if(!in||!out){if(in)in.close();if(out)out.close();return false;}uint8_t buf[1024];while(in.available()){size_t n=in.read(buf,sizeof(buf));if(!n)break;if(out.write(buf,n)!=n){in.close();out.close();SD.remove(dst);return false;}}in.close();out.close();return true;}
  in.close();if(!SD.mkdir(dst))return false;File dir=SD.open(src);if(!dir)return false;File e;while((e=dir.openNextFile())){String n=getFileName(e.name());bool childDir=e.isDirectory();e.close();String a=src=="/"?"/"+n:src+"/"+n;String b=dst=="/"?"/"+n:dst+"/"+n;if(!childDir&&!isMP3(n))continue;if(!copyTree(a,b,depth+1)){dir.close();return false;}}dir.close();return true;
}

void handleCoverArt()
{
  if(!currentTrack.length()){webServer.send(404,"text/plain","No track");return;}
  String base=currentTrack;int dot=base.lastIndexOf('.');if(dot>base.lastIndexOf('/'))base=base.substring(0,dot);
  const char* exts[]={".jpg",".jpeg",".png"};
  uint8_t* imageData=nullptr;size_t imageSize=0;const char* mime="image/jpeg";
  if(sdMutex && xSemaphoreTake(sdMutex,pdMS_TO_TICKS(250))!=pdTRUE){webServer.send(503,"text/plain","SD busy");return;}
  for(uint8_t i=0;i<3;i++){String path=base+exts[i];if(!SD.exists(path))continue;File f=SD.open(path,FILE_READ);if(!f||f.isDirectory()){if(f)f.close();continue;}size_t sz=f.size();if(sz==0||sz>196608){f.close();continue;}uint8_t* buf=(uint8_t*)malloc(sz);if(!buf){f.close();continue;}size_t got=f.read(buf,sz);f.close();if(got==sz){imageData=buf;imageSize=sz;mime=(i==2)?"image/png":"image/jpeg";break;}free(buf);}
  if(sdMutex)xSemaphoreGive(sdMutex);
  if(!imageData){webServer.send(404,"text/plain","No cover art");return;}
  webServer.sendHeader("Cache-Control","public, max-age=3600");webServer.setContentLength(imageSize);webServer.send(200,mime,"");webServer.sendContent((const char*)imageData,imageSize);free(imageData);
}
void handleCoverArtLocked(){handleCoverArt();}

void handleDownload(){String path=normalizePath(webServer.arg("path"));if(!safePath(path)||!SD.exists(path)){webServer.send(404,"text/plain","Not found");return;}File f=SD.open(path,FILE_READ);if(!f||f.isDirectory()){if(f)f.close();webServer.send(400,"text/plain","File required");return;}String name=getFileName(path);webServer.sendHeader("Content-Disposition","attachment; filename=\""+name+"\"");webServer.streamFile(f,"application/octet-stream");f.close();}
void handleRename(){String path=normalizePath(webServer.arg("path"));String name=webServer.arg("name");name.trim();if(!safePath(path)||path=="/"||!SD.exists(path)||!validFolderName(name)){webServer.send(400,"text/plain","Invalid path/name");return;}int slash=path.lastIndexOf('/');String parent=slash<=0?"/":path.substring(0,slash);String dst=parent=="/"?"/"+name:parent+"/"+name;if(!isDirectoryPath(path)&&isMP3(path)&&!isMP3(name))dst+=".mp3";if(SD.exists(dst)){webServer.send(409,"text/plain","Already exists");return;}if(path==currentTrack&&!stopAudioForStorageOperation()){webServer.send(503,"text/plain","Audio task did not stop in time");return;}if(!SD.rename(path,dst)){webServer.send(500,"text/plain","Rename failed");return;}if(currentFolder==path)currentFolder=dst;buildPlaylist();rebuildMp3PathsCache();webServer.send(200,"text/plain","OK");}
void handleCopy(){String path=normalizePath(webServer.arg("path"));String dst=normalizePath(webServer.arg("dest"));if(!safePath(path)||!safePath(dst)||path=="/"||dst=="/"||path==dst||dst.startsWith(path+"/")){webServer.send(400,"text/plain","Invalid paths");return;}if(!SD.exists(path)){webServer.send(404,"text/plain","Source missing");return;}if(!copyTree(path,dst)){webServer.send(500,"text/plain","Copy failed; destination may exist or SD may be full");return;}buildPlaylist();rebuildMp3PathsCache();webServer.send(200,"text/plain","OK");}
void handleMove(){String path=normalizePath(webServer.arg("path"));String dst=normalizePath(webServer.arg("dest"));if(!safePath(path)||!safePath(dst)||path=="/"||dst=="/"||path==dst||dst.startsWith(path+"/")){webServer.send(400,"text/plain","Invalid paths");return;}if(!SD.exists(path)||SD.exists(dst)){webServer.send(409,"text/plain","Missing source or destination exists");return;}if(path==currentTrack&&!stopAudioForStorageOperation()){webServer.send(503,"text/plain","Audio task did not stop in time");return;}if(!SD.rename(path,dst)){webServer.send(500,"text/plain","Move failed");return;}if(currentFolder==path)currentFolder="/";buildPlaylist();rebuildMp3PathsCache();webServer.send(200,"text/plain","OK");}
bool isDirectoryPath(const String& path){File f=SD.open(path);bool d=f&&f.isDirectory();if(f)f.close();return d;}

void handleNotFound()
{
  addSecurityHeaders();
  Serial.print("[WEB] 404: ");
  Serial.println(webServer.uri());

  webServer.send(
    404,
    "text/plain",
    "404 Not Found"
  );
}


// ============================================================
// TFT INITIALIZATION
// ============================================================

void setupTft()
{
  pinMode(TFT_BL_PIN,OUTPUT);
  analogWrite(TFT_BL_PIN,0);
  loadDisplaySettings();
  tft.init();

  tft.setRotation(
    TFT_ROTATION
  );

  // Keep this fixed.
  // We are correcting R/B in the browser,
  // not by changing this setting.
  tft.setSwapBytes(
    true
  );

  displayIsAwake=true;displayLastActivityMs=millis();applyTftBrightness(displayBrightness);
  tft.fillScreen(TFT_BLACK);

  Serial.print(
    "[TFT] READY: "
  );

  Serial.print(
    tft.width()
  );

  Serial.print(
    " x "
  );

  Serial.println(tft.height());
  Serial.printf("[TFT] actual=%dx%d | BL GPIO%d | brightness=%u\n",tft.width(),tft.height(),TFT_BL_PIN,displayBrightness);
}

// ============================================================
// SD-LOCKED WEB HANDLERS
// Only handlers that actually access the SD card take sdMutex.
// Lightweight controls/status requests must not block the decoder.
// ============================================================

void handleFolderLocked(){if(sdMutex)xSemaphoreTake(sdMutex,portMAX_DELAY);handleFolder();if(sdMutex)xSemaphoreGive(sdMutex);}
// handleDelete() خودش در بازه‌های لازم sdMutex را می‌گیرد؛ wrapper نباید دوباره قفل بگیرد.
void handleDeleteLocked(){handleDelete();}

void handleAlarmAddLocked(){if(sdMutex)xSemaphoreTake(sdMutex,portMAX_DELAY);handleAlarmAdd();if(sdMutex)xSemaphoreGive(sdMutex);}
void handleAlarmDeleteLocked(){if(sdMutex)xSemaphoreTake(sdMutex,portMAX_DELAY);handleAlarmDelete();if(sdMutex)xSemaphoreGive(sdMutex);}
void handleAlarmRenameLocked()
{
  if(sdMutex)xSemaphoreTake(sdMutex,portMAX_DELAY);
  if(!webServer.hasArg("id") || !webServer.hasArg("name")){webServer.send(400,"text/plain","Missing id/name");if(sdMutex)xSemaphoreGive(sdMutex);return;}
  uint32_t id=(uint32_t)webServer.arg("id").toInt(); String name=webServer.arg("name"); name.trim();
  if(!name.length() || name.length()>48){webServer.send(400,"text/plain","Invalid name");if(sdMutex)xSemaphoreGive(sdMutex);return;}
  if(alarmMutex)xSemaphoreTake(alarmMutex,portMAX_DELAY); int ix=findAlarmIndex(id);
  if(ix<0){if(alarmMutex)xSemaphoreGive(alarmMutex);webServer.send(404,"text/plain","Alarm not found");if(sdMutex)xSemaphoreGive(sdMutex);return;}
  String old=alarms[ix].name; alarms[ix].name=name; bool ok=saveAlarmsToSD(); if(!ok)alarms[ix].name=old;
  if(alarmMutex)xSemaphoreGive(alarmMutex); webServer.send(ok?200:500,"application/json",ok?"{\"ok\":true}":"{\"ok\":false}");
  if(sdMutex)xSemaphoreGive(sdMutex);
}

void handleAlarmToggleLocked(){if(sdMutex)xSemaphoreTake(sdMutex,portMAX_DELAY);handleAlarmToggle();if(sdMutex)xSemaphoreGive(sdMutex);}
void handleRelayNamesPostLocked(){if(sdMutex)xSemaphoreTake(sdMutex,portMAX_DELAY);handleRelayNamesPost();if(sdMutex)xSemaphoreGive(sdMutex);}
void handleDownloadLocked(){if(sdMutex)xSemaphoreTake(sdMutex,portMAX_DELAY);handleDownload();if(sdMutex)xSemaphoreGive(sdMutex);}
void handleRenameLocked(){if(sdMutex)xSemaphoreTake(sdMutex,portMAX_DELAY);handleRename();if(sdMutex)xSemaphoreGive(sdMutex);}
void handleCopyLocked(){if(sdMutex)xSemaphoreTake(sdMutex,portMAX_DELAY);handleCopy();if(sdMutex)xSemaphoreGive(sdMutex);}
void handleMoveLocked(){if(sdMutex)xSemaphoreTake(sdMutex,portMAX_DELAY);handleMove();if(sdMutex)xSemaphoreGive(sdMutex);}
void handleMakeFolderLocked(){if(sdMutex)xSemaphoreTake(sdMutex,portMAX_DELAY);handleMakeFolder();if(sdMutex)xSemaphoreGive(sdMutex);}
void handleRemoveFolderLocked(){if(sdMutex)xSemaphoreTake(sdMutex,portMAX_DELAY);handleRemoveFolder();if(sdMutex)xSemaphoreGive(sdMutex);}
void handleSeekLocked(){if(sdMutex)xSemaphoreTake(sdMutex,portMAX_DELAY);handleSeek();if(sdMutex)xSemaphoreGive(sdMutex);}

// ============================================================
// WEB SERVER SETUP
// ============================================================

void setupWebServer()
{
  // Fast routes stay completely outside the SD mutex.
  webServer.on("/", HTTP_GET, handleMusicRoot);
  webServer.on("/music", HTTP_GET, handleMusicRoot);
  webServer.on("/play", HTTP_GET, handlePlay);
  webServer.on("/toggle", HTTP_GET, handlePlayToggle);
  webServer.on("/pause", HTTP_GET, handlePause);
  webServer.on("/stop", HTTP_GET, handleStop);
  webServer.on("/next", HTTP_GET, handleNext);
  webServer.on("/prev", HTTP_GET, handlePrevious);
  webServer.on("/playfile", HTTP_GET, handlePlayFile);
  webServer.on("/mode", HTTP_GET, handleMode);
  webServer.on("/volume", HTTP_GET, handleVolume);
  webServer.on("/eq", HTTP_GET, handleEQ);
  webServer.on("/speed", HTTP_GET, handlePlaybackSpeed);
  webServer.on("/relay/manual", HTTP_GET, handleManualRelay);
  webServer.on("/api/status", HTTP_GET, handleApiStatus);
  webServer.on("/api/security/login",HTTP_POST,secLogin);
  webServer.on("/api/security/enroll",HTTP_POST,secEnroll);
  webServer.on("/api/security/password",HTTP_POST,secPassword);
  webServer.on("/api/security/admin/delete",HTTP_POST,secAdminDelete);
  webServer.on("/api/security/list",HTTP_GET,secList);
  webServer.on("/api/security/mac",HTTP_POST,secMac);
  webServer.on("/api/security/filter",HTTP_POST,secFilter);
  webServer.on("/api/security/wifi",HTTP_POST,secWifi);
  webServer.on("/api/security/public-reset",HTTP_POST,secPublicReset);
  webServer.on("/api/security/stations",HTTP_GET,secStations);
  webServer.on("/api/display", HTTP_GET, handleApiDisplaySettings);
  webServer.on("/api/display", HTTP_POST, handleApiDisplaySettings);
  webServer.on("/api/joystick", HTTP_GET, handleApiJoystickLocked);
  webServer.on("/api/joystick", HTTP_POST, handleApiJoystickLocked);
  webServer.on("/api/time", HTTP_GET, handleApiTime);
  webServer.on("/api/alarms", HTTP_GET, handleApiAlarms);
  webServer.on("/api/relay-names", HTTP_GET, handleApiRelayNames);
  webServer.on("/api/mp3", HTTP_GET, handleApiMp3);
  webServer.on("/api/all-files", HTTP_GET, handleApiAllFilesLocked);
  webServer.on("/clock", HTTP_POST, handleClockPost);

  // SD-backed routes take the mutex only for the duration of their handler.
  webServer.on("/folder", HTTP_GET, handleFolderLocked);
  webServer.on("/delete", HTTP_GET, handleDeleteLocked);
  webServer.on("/upload", HTTP_POST, handleUploadChunkDone, handleUploadChunk);
  webServer.on("/upload-finish", HTTP_POST, handleUploadFinish);
  webServer.on("/upload-cancel", HTTP_POST, handleUploadCancel);
  webServer.on("/seek", HTTP_GET, handleSeekLocked);
  webServer.on("/api/list", HTTP_GET, handleApiList);
  webServer.on("/cover", HTTP_GET, handleCoverArtLocked);
  webServer.on("/relay/names", HTTP_POST, handleRelayNamesPostLocked);
  webServer.on("/download", HTTP_GET, handleDownloadLocked);
  webServer.on("/rename", HTTP_GET, handleRenameLocked);
  webServer.on("/copy", HTTP_GET, handleCopyLocked);
  webServer.on("/move", HTTP_GET, handleMoveLocked);
  webServer.on("/mkdir", HTTP_GET, handleMakeFolderLocked);
  webServer.on("/rmdir", HTTP_GET, handleRemoveFolderLocked);
  webServer.on("/alarm/add", HTTP_POST, handleAlarmAddLocked);
  webServer.on("/alarm/edit", HTTP_POST, handleAlarmAddLocked);
  webServer.on("/alarm/delete", HTTP_POST, handleAlarmDeleteLocked);
  webServer.on("/alarm/toggle", HTTP_POST, handleAlarmToggleLocked);
  webServer.on("/alarm/rename", HTTP_POST, handleAlarmRenameLocked);
  webServer.onNotFound(handleNotFound);

  const char* securityHeaders[]={"X-Admin-Token"};
  webServer.collectHeaders(securityHeaders,1);
  webServer.begin();

  Serial.println(
    "[WEB] Server started"
  );
}


// ==================== USER JOYSTICK MAPPING ====================
// Mapping is stored in ESP32 NVS (flash), independent of the SD card.
Preferences joystickPrefs;
const char* joyActionNames[7]={"prev","next","voldown","volup","toggle","stop","off"};
uint8_t joyActionMap[5]={0,1,2,3,4};
int8_t joyActionFromName(const String& n){for(int i=0;i<7;i++)if(n==joyActionNames[i])return i;return -1;}
void loadJoystickConfig(){
  uint8_t stored[5];
  if(!joystickPrefs.begin("padhanis", true))return;
  size_t n=joystickPrefs.getBytes("joymap",stored,sizeof(stored));
  joystickPrefs.end();
  if(n!=sizeof(stored))return;
  for(int i=0;i<5;i++)if(stored[i]>6)return;
  for(int i=0;i<5;i++)joyActionMap[i]=stored[i];
}
bool saveJoystickConfig(){
  if(!joystickPrefs.begin("padhanis", false))return false;
  size_t n=joystickPrefs.putBytes("joymap",joyActionMap,sizeof(joyActionMap));
  joystickPrefs.end();
  return n==sizeof(joyActionMap);
}
void handleApiJoystick(){
  if(webServer.method()==HTTP_POST){
    uint8_t proposed[5];
    bool used[6]={false,false,false,false,false,false};for(int i=0;i<5;i++){String k="g"+String(i);if(!webServer.hasArg(k.c_str())){webServer.send(400,"application/json","{\"ok\":false}");return;}int a=joyActionFromName(webServer.arg(k.c_str()));if(a<0){webServer.send(400,"application/json","{\"ok\":false,\"error\":\"invalid\"}");return;}if(a!=6&&used[a]){webServer.send(400,"application/json","{\"ok\":false,\"error\":\"duplicate\"}");return;}if(a!=6)used[a]=true;proposed[i]=(uint8_t)a;}
    uint8_t old[5];memcpy(old,joyActionMap,sizeof(old));memcpy(joyActionMap,proposed,sizeof(proposed));
    if(!saveJoystickConfig()){memcpy(joyActionMap,old,sizeof(old));webServer.send(500,"application/json","{\"ok\":false}");return;}
    webServer.send(200,"application/json","{\"ok\":true}");return;
  }
  String j="{\"map\":[";for(int i=0;i<5;i++){if(i)j+=',';j+=(char)34;j+=joyActionNames[joyActionMap[i]];j+=(char)34;}j+="]}";
  webServer.sendHeader("Cache-Control","no-store");webServer.send(200,"application/json; charset=utf-8",j);
}
void handleApiJoystickLocked(){if(sdMutex)xSemaphoreTake(sdMutex,portMAX_DELAY);handleApiJoystick();if(sdMutex)xSemaphoreGive(sdMutex);}

// ==================== TFT MUSIC UI / JOYSTICK ====================
int musicUiSelection = 0;
uint32_t musicUiLastDraw = 0;
uint32_t joyButtonDownAt = 0;
bool joyButtonHandled = false;
uint32_t lastRtcRefresh = 0;
bool musicUiRedrawPending = true;
bool musicUiHomePending = false;
bool relayTftPage=false;
uint8_t relayTftSelection=0;
uint8_t tftMenuState=0; // 0=normal, 1=menu, 2=display, 3=alarms, 4=connection, 5=public reset confirmation
volatile bool publicResetRequested=false;
uint8_t tftPublicResetChoice=0;
uint8_t tftMenuSelection=0;
uint8_t tftAlarmSelection=0;
bool tftMenuFrameReady=false;
uint8_t joyClickCount=0;
uint32_t joyLastClickMs=0;
const uint32_t JOY_CLICK_WINDOW_MS=2000;
const uint32_t JOY_SINGLE_CLICK_DELAY_MS=800;
uint32_t joyFirstClickMs=0;

// Layout uses the rotated panel dimensions: current landscape panel is 280x240.
static const int TFT_UI_X=30;
static const int TFT_UI_W=220;
static const int TFT_UI_H=240;
static bool tftMusicFrameReady=false, tftRelayFrameReady=false;
static String tftCachedTrack="";
static int tftCachedStatus=-1, tftCachedVolume=-1, tftCachedTrackNo=-1;
static int tftCachedProgress=-1, tftCachedVolumePixels=-1;
static uint32_t tftCachedSecond=0xFFFFFFFFUL, tftCachedDurationSecond=0xFFFFFFFFUL;
static int tftCachedRelaySelection=-1;
static int tftCachedRelayState[8]={-1,-1,-1,-1,-1,-1,-1,-1};
static String tftCachedRelayNames[8];

static String tftFormatTime(uint32_t ms){uint32_t sec=ms/1000;char b[12];snprintf(b,sizeof(b),"%02lu:%02lu",(unsigned long)(sec/60),(unsigned long)(sec%60));return String(b);}
static uint32_t tftCurrentPosition(uint32_t now){uint32_t pos=seekBaseMs;if(playing&&!paused&&now>=trackStartedMs)pos+=(uint32_t)((now-trackStartedMs)*playbackSpeed);if(trackDurationMs&&pos>trackDurationMs)pos=trackDurationMs;return pos;}

static void drawMusicStaticFrame(){
  const int x=TFT_UI_X,w=TFT_UI_W;
  tft.fillScreen(TFT_BLACK);
  tft.fillRect(x-30,0,w+60,28,TFT_DARKCYAN);tft.setTextColor(TFT_WHITE,TFT_DARKCYAN);tft.setTextSize(2);tft.setCursor(x+7,6);tft.print("   PADHANIS AUDIO");
  tft.drawRoundRect(x+8,38,w-16,48,8,TFT_DARKGREY);
  tft.fillCircle(x+23,62,13,TFT_CYAN);tft.fillCircle(x+23,62,7,TFT_BLACK);
  tft.setTextSize(1);tft.setTextColor(TFT_WHITE,TFT_BLACK);tft.setCursor(x+8,94);tft.print("STATUS");
  tft.setCursor(x+w-62,94);tft.print("VOL");
  int cy=124;int xs[4]={x+w/2-72,x+w/2-24,x+w/2+24,x+w/2+72};
  for(int i=0;i<4;i++)tft.drawCircle(xs[i],cy,15,TFT_CYAN);
  tft.setTextColor(TFT_WHITE,TFT_BLACK);tft.setTextSize(2);
  tft.setCursor(xs[0]-5,cy-8);tft.print("|");tft.print("<");
  tft.setCursor(xs[1]-5,cy-8);tft.print("S");
  tft.setCursor(xs[3]-5,cy-8);tft.print(">");tft.print("|");
  tft.drawRoundRect(x+8,153,w-16,8,3,TFT_DARKGREY);
  tft.setTextSize(1);tft.setTextColor(TFT_LIGHTGREY,TFT_BLACK);
  tft.setCursor(x+8,166);tft.print("00:00");tft.setCursor(x+w-48,166);tft.print("00:00");
  tft.setTextColor(TFT_WHITE,TFT_BLACK);tft.setCursor(x+8,187);tft.print("VOLUME");
  tft.drawRoundRect(x+60,184,w-72,9,3,TFT_DARKGREY);
  tft.setTextColor(TFT_CYAN,TFT_BLACK);tft.setCursor(x+8,207);tft.print("TRACK");
  tft.setTextColor(TFT_DARKGREY,TFT_BLACK);tft.setCursor(x+7,TFT_UI_H-14);tft.print("3 CLICKS: OPEN MENU");
  tftMusicFrameReady=true;tftCachedTrack="\x01";tftCachedStatus=-1;tftCachedVolume=-1;tftCachedTrackNo=-1;tftCachedProgress=-1;tftCachedVolumePixels=-1;tftCachedSecond=0xFFFFFFFFUL;tftCachedDurationSecond=0xFFFFFFFFUL;
}

void drawMusicTftScreen(bool force=false){
  const uint32_t now=millis();const int x=TFT_UI_X,w=TFT_UI_W;
  if(!force&&tftMusicFrameReady&&now-musicUiLastDraw<50)return;musicUiLastDraw=now;
  if(force||!tftMusicFrameReady)drawMusicStaticFrame();
  String title=getFileName(currentTrack);if(!title.length())title="No track selected";
  static String marqueeSource="";static uint32_t marqueeStartMs=0,marqueeLastDrawMs=0;static int marqueeOffset=0;
  const int titleX=x+46,titleY=54,titleW=w-58,titleH=24;tft.setTextSize(2);int titlePixelWidth=tft.textWidth(title);
  if(title!=marqueeSource){marqueeSource=title;marqueeStartMs=now;marqueeLastDrawMs=0;marqueeOffset=0;tftCachedTrack="\x01";}
  if(titlePixelWidth<=titleW){if(title!=tftCachedTrack){tft.fillRect(x+42,43,w-52,37,TFT_BLACK);tft.setTextColor(TFT_WHITE,TFT_BLACK);tft.setCursor(titleX,titleY);tft.print(title);tftCachedTrack=title;}}
  else if(now-marqueeLastDrawMs>=55){marqueeLastDrawMs=now;const int travel=titlePixelWidth+36;marqueeOffset=(int)(((now-marqueeStartMs)/65UL)%((uint32_t)travel));tft.fillRect(x+42,43,w-52,37,TFT_BLACK);tft.setViewport(titleX,43,titleW,titleH);tft.setTextColor(TFT_WHITE,TFT_BLACK);tft.setCursor(titleX-marqueeOffset,titleY);tft.print(title);tft.setCursor(titleX-marqueeOffset+titlePixelWidth+36,titleY);tft.print(title);tft.resetViewport();}
  int status=playing&&!paused?1:paused?2:0;
  if(status!=tftCachedStatus){tft.fillRect(x+7,91,88,15,TFT_BLACK);tft.setTextSize(1);tft.setCursor(x+8,94);tft.setTextColor(status==1?TFT_GREEN:status==2?TFT_YELLOW:TFT_LIGHTGREY,TFT_BLACK);tft.print(status==1?"PLAYING":status==2?"PAUSED":"STOPPED");
    int cy=124,cx=x+w/2+24;tft.fillRect(cx-10,cy-10,20,20,TFT_BLACK);tft.setTextColor(TFT_WHITE,TFT_BLACK);tft.setTextSize(2);tft.setCursor(cx-5,116);tft.print(status==1?"||":">");tftCachedStatus=status;}
  int volumePct=(int)round(volumeGain*100.0f);if(volumePct!=tftCachedVolume){tft.fillRect(x+w-60,91,55,15,TFT_BLACK);tft.setTextSize(1);tft.setTextColor(TFT_WHITE,TFT_BLACK);tft.setCursor(x+w-62,94);tft.print("VOL ");tft.print(volumePct);tft.print('%');tftCachedVolume=volumePct;}
  int trackNo=currentIndex>=0?currentIndex+1:0;if(trackNo!=tftCachedTrackNo){tft.fillRect(x+43,203,90,15,TFT_BLACK);tft.setTextColor(TFT_CYAN,TFT_BLACK);tft.setTextSize(1);tft.setCursor(x+43,207);tft.print(trackNo);tft.print(" / ");tft.print(playlistCount);tftCachedTrackNo=trackNo;}
  uint32_t pos=tftCurrentPosition(now),dur=trackDurationMs;int innerW=w-18;int progressPx=dur?constrain((int)((uint64_t)pos*innerW/dur),0,innerW):0;
  if(tftCachedProgress<0){if(progressPx>0)tft.fillRect(x+9,154,progressPx,6,TFT_CYAN);tftCachedProgress=progressPx;}
  else if(progressPx>tftCachedProgress)tft.fillRect(x+9+tftCachedProgress,154,progressPx-tftCachedProgress,6,TFT_CYAN);
  else if(progressPx<tftCachedProgress)tft.fillRect(x+9+progressPx,154,tftCachedProgress-progressPx,6,TFT_BLACK);
  tftCachedProgress=progressPx;
  uint32_t sec=pos/1000,durSec=dur/1000;if(sec!=tftCachedSecond||durSec!=tftCachedDurationSecond){tft.fillRect(x+7,164,52,13,TFT_BLACK);tft.fillRect(x+w-52,164,48,13,TFT_BLACK);tft.setTextSize(1);tft.setTextColor(TFT_LIGHTGREY,TFT_BLACK);tft.setCursor(x+8,166);tft.print(tftFormatTime(pos));tft.setCursor(x+w-48,166);tft.print(tftFormatTime(dur));tftCachedSecond=sec;tftCachedDurationSecond=durSec;}
  int maxVolW=w-74;int volumePx=constrain((int)round(volumeGain/1.2f*maxVolW),0,maxVolW);
  if(tftCachedVolumePixels<0){if(volumePx>0)tft.fillRect(x+61,185,volumePx,7,TFT_GREEN);tftCachedVolumePixels=volumePx;}
  else if(volumePx>tftCachedVolumePixels)tft.fillRect(x+61+tftCachedVolumePixels,185,volumePx-tftCachedVolumePixels,7,TFT_GREEN);
  else if(volumePx<tftCachedVolumePixels)tft.fillRect(x+61+volumePx,185,tftCachedVolumePixels-volumePx,7,TFT_BLACK);
  tftCachedVolumePixels=volumePx;
}

static void drawRelayCell(uint8_t i,uint8_t active){
  int col=i%4,row=i/4,cw=50,ch=70,gap=5,margin=2,x=TFT_UI_X+margin+col*(cw+gap),y=42+row*(ch+10);
  bool on=(active&(1U<<i))!=0,sel=(relayTftSelection==i);uint16_t bg=on?TFT_DARKGREEN:0x4208;uint16_t edge=sel?TFT_YELLOW:on?TFT_GREEN:TFT_DARKGREY;
  tft.fillRoundRect(x,y,cw,ch,7,bg);tft.drawRoundRect(x,y,cw,ch,7,edge);
  tft.setTextColor(on?TFT_WHITE:TFT_LIGHTGREY,bg);tft.setTextSize(1);String n=relayNames[i];if(n.length()>7)n=n.substring(0,7);int tw=tft.textWidth(n);tft.setCursor(x+(cw-tw)/2,y+19);tft.print(n);
  tft.setTextSize(2);tft.setCursor(x+cw/2-10,y+39);tft.print(on?"ON":"OFF");
  tftCachedRelayState[i]=on?1:0;tftCachedRelayNames[i]=relayNames[i];
}
void drawRelayTftScreen(bool force=false){
  uint32_t now=millis();if(!force&&tftRelayFrameReady&&now-musicUiLastDraw<50)return;musicUiLastDraw=now;
  uint8_t active=(uint8_t)relayEffectiveMask;
  if(force||!tftRelayFrameReady){tft.fillScreen(TFT_BLACK);tft.fillRect(TFT_UI_X,0,TFT_UI_W,28,TFT_DARKCYAN);tft.setTextColor(TFT_WHITE,TFT_DARKCYAN);tft.setTextSize(2);tft.setCursor(TFT_UI_X+8,6);tft.print("PADHANIS");tft.setTextSize(1);tft.setTextColor(TFT_CYAN,TFT_BLACK);tft.setCursor(TFT_UI_X+5,TFT_UI_H-14);tft.print("3 CLICKS: OPEN MENU");tftRelayFrameReady=true;tftCachedRelaySelection=-1;for(int i=0;i<8;i++){tftCachedRelayState[i]=-1;tftCachedRelayNames[i]="";}}
  for(uint8_t i=0;i<8;i++){bool state=(active&(1U<<i))!=0;if(tftCachedRelayState[i]!=(state?1:0)||tftCachedRelayNames[i]!=relayNames[i]||tftCachedRelaySelection==(int)i||relayTftSelection==i)drawRelayCell(i,active);}
  tftCachedRelaySelection=relayTftSelection;
}
void drawTftMenuPage(){
  tft.fillScreen(TFT_BLACK);tft.fillRect(TFT_UI_X,0,TFT_UI_W,28,TFT_DARKCYAN);
  tft.setTextColor(TFT_WHITE,TFT_DARKCYAN);tft.setTextSize(2);tft.setCursor(TFT_UI_X+8,6);tft.print("PADHANIS");
  const char* labels[4]={"DISPLAY SETTINGS","CHECK ALARMS","CONNECT TO DEVICE","BACK"};
  for(uint8_t i=0;i<4;i++){int y=48+i*42;bool sel=i==tftMenuSelection;uint16_t bg=sel?TFT_DARKCYAN:TFT_BLACK;
    tft.fillRoundRect(TFT_UI_X+5,y,TFT_UI_W-10,32,6,bg);tft.drawRoundRect(TFT_UI_X+5,y,TFT_UI_W-10,32,6,sel?TFT_YELLOW:TFT_DARKGREY);
    tft.setTextSize(1);tft.setTextColor(sel?TFT_WHITE:TFT_LIGHTGREY,bg);tft.setCursor(TFT_UI_X+14,y+12);tft.print(labels[i]);}
  tft.setTextSize(1);tft.setTextColor(TFT_CYAN,TFT_BLACK);tft.setCursor(TFT_UI_X+5,226);tft.print("UP/DOWN SELECT  CLICK ENTER");
}
void drawTftDisplaySettings(){
  tft.fillScreen(TFT_BLACK);tft.fillRect(TFT_UI_X,0,TFT_UI_W,28,TFT_DARKCYAN);
  tft.setTextColor(TFT_WHITE,TFT_DARKCYAN);tft.setTextSize(2);tft.setCursor(TFT_UI_X+8,6);tft.print("DISPLAY");
  tft.setTextSize(1);tft.setTextColor(TFT_WHITE,TFT_BLACK);
  tft.setCursor(TFT_UI_X+8,54);tft.printf("Brightness: %u%%",(unsigned)(displayBrightness*100/255));
  tft.drawRoundRect(TFT_UI_X+8,72,TFT_UI_W-16,12,4,TFT_DARKGREY);tft.fillRoundRect(TFT_UI_X+10,74,(TFT_UI_W-20)*(displayBrightness-5)/250,8,3,TFT_CYAN);
  tft.setCursor(TFT_UI_X+8,108);tft.printf("Always On: %s",displayAlwaysOn?"ON":"OFF");
  tft.setCursor(TFT_UI_X+8,140);tft.printf("Auto off: %u min",(unsigned)displayTimeoutMinutes);
  tft.setTextColor(TFT_CYAN,TFT_BLACK);tft.setCursor(TFT_UI_X+8,190);tft.print("UP/DOWN: BRIGHTNESS");
  tft.setCursor(TFT_UI_X+8,204);tft.print("LEFT/RIGHT: TIMEOUT");
  tft.setCursor(TFT_UI_X+8,226);tft.print(tftBackGesture?"CLICK: ALWAYS ON  HOLD: BACK":"CLICK: ALWAYS ON  3 CLICKS: BACK");
}
void drawTftAlarmList(){
  tft.fillScreen(TFT_BLACK);tft.fillRect(TFT_UI_X,0,TFT_UI_W,28,TFT_DARKCYAN);
  tft.setTextColor(TFT_WHITE,TFT_DARKCYAN);tft.setTextSize(2);tft.setCursor(TFT_UI_X+8,6);tft.print("ALARMS");
  tft.setTextSize(1);
  if(alarmMutex)xSemaphoreTake(alarmMutex,portMAX_DELAY);
  if(!sdReady||alarmCount==0){tft.setTextColor(TFT_LIGHTGREY,TFT_BLACK);tft.setCursor(TFT_UI_X+8,72);tft.print(!sdReady?"SD CARD UNAVAILABLE":"NO ALARMS SAVED");}
  else{
    if(tftAlarmSelection>=alarmCount)tftAlarmSelection=alarmCount-1;
    int first=(tftAlarmSelection/5)*5;
    for(int row=0;row<5&&first+row<alarmCount;row++){int ix=first+row;const AlarmItem& a=alarms[ix];int y=40+row*34;bool sel=ix==tftAlarmSelection;uint16_t bg=sel?TFT_DARKCYAN:TFT_BLACK;
      tft.fillRoundRect(TFT_UI_X+4,y,TFT_UI_W-8,28,4,bg);tft.setTextColor(sel?TFT_WHITE:TFT_LIGHTGREY,bg);tft.setCursor(TFT_UI_X+10,y+5);String nm=a.name;if(nm.length()>16)nm=nm.substring(0,16);tft.print(nm);
      tft.setCursor(TFT_UI_X+10,y+17);tft.printf("%s  %s",a.time.c_str(),a.enabled?"ON":"OFF");}
  }
  if(alarmMutex)xSemaphoreGive(alarmMutex);
  tft.setTextColor(TFT_CYAN,TFT_BLACK);tft.setCursor(TFT_UI_X+5,226);tft.print("UP/DOWN SELECT  CLICK TOGGLE");
}
void drawTftPublicReset(){
  tft.fillScreen(TFT_BLACK);tft.fillRect(TFT_UI_X,0,TFT_UI_W,28,TFT_RED);
  tft.setTextColor(TFT_WHITE,TFT_RED);tft.setTextSize(2);tft.setCursor(TFT_UI_X+8,6);tft.print("RESET ACCESS");
  tft.setTextSize(1);tft.setTextColor(TFT_WHITE,TFT_BLACK);
  tft.setCursor(TFT_UI_X+8,54);tft.print("Make device PUBLIC?");
  tft.setCursor(TFT_UI_X+8,78);tft.print("All admins and MAC lists");
  tft.setCursor(TFT_UI_X+8,92);tft.print("will be erased. Wi-Fi stays.");
  tft.fillRoundRect(TFT_UI_X+8,132,TFT_UI_W-16,28,5,tftPublicResetChoice?TFT_BLACK:TFT_DARKGREEN);
  tft.drawRoundRect(TFT_UI_X+8,132,TFT_UI_W-16,28,5,TFT_WHITE);tft.setCursor(TFT_UI_X+18,142);tft.print("CANCEL");
  tft.fillRoundRect(TFT_UI_X+8,170,TFT_UI_W-16,28,5,tftPublicResetChoice?TFT_DARKRED:TFT_BLACK);
  tft.drawRoundRect(TFT_UI_X+8,170,TFT_UI_W-16,28,5,TFT_WHITE);tft.setCursor(TFT_UI_X+18,180);tft.print("CONFIRM PUBLIC RESET");
  tft.setTextColor(TFT_YELLOW,TFT_BLACK);tft.setCursor(TFT_UI_X+5,226);tft.print("UP/DOWN SELECT  CLICK OK");
}
void drawTftConnection(){
  tft.fillScreen(TFT_BLACK);tft.fillRect(TFT_UI_X,0,TFT_UI_W,28,TFT_DARKCYAN);
  tft.setTextColor(TFT_WHITE,TFT_DARKCYAN);tft.setTextSize(2);tft.setCursor(TFT_UI_X+8,6);tft.print("CONNECT");
  tft.setTextSize(1);tft.setTextColor(TFT_WHITE,TFT_BLACK);
  tft.setCursor(TFT_UI_X+8,48);tft.print("Wi-Fi:");tft.setCursor(TFT_UI_X+8,62);tft.print(wifiSsid);
  tft.setCursor(TFT_UI_X+8,88);tft.print("Password:");tft.setCursor(TFT_UI_X+8,102);tft.print(wifiPassword);
  tft.setCursor(TFT_UI_X+8,128);tft.print("Device address:");
  tft.setCursor(TFT_UI_X+8,142);String localUrl="http://";String localIp=WiFi.softAPIP().toString();if(WiFi.getMode()==WIFI_AP&&localIp!="0.0.0.0"){localUrl+=localIp;tft.print(localUrl);}else tft.print("Wi-Fi AP OFF");
  tft.setTextColor(TFT_YELLOW,TFT_BLACK);tft.setCursor(TFT_UI_X+8,178);tft.print("QR CODE NOT AVAILABLE");
  tft.setTextColor(TFT_CYAN,TFT_BLACK);tft.setCursor(TFT_UI_X+8,226);tft.print(tftBackGesture?"HOLD 1.2s: BACK":"3 CLICKS: BACK");
}
void serviceTftUi(){
  if(displayWebUpdatePending){displayWebUpdatePending=false;wakeTftDisplay();applyTftBrightness(displayBrightness);musicUiRedrawPending=true;}
  serviceTftPower();if(!displayIsAwake)return;
  if(displayNeedsRedraw){tftMusicFrameReady=false;tftRelayFrameReady=false;tftMenuFrameReady=false;musicUiRedrawPending=true;displayNeedsRedraw=false;}
  if(tftMenuState){
    if(!tftMenuFrameReady||musicUiRedrawPending){
      if(tftMenuState==1)drawTftMenuPage();else if(tftMenuState==2)drawTftDisplaySettings();else if(tftMenuState==3)drawTftAlarmList();else if(tftMenuState==4)drawTftConnection();else if(tftMenuState==5)drawTftPublicReset();
      tftMenuFrameReady=true;
    }
  }else if(relayTftPage){if(!tftRelayFrameReady||musicUiRedrawPending)drawRelayTftScreen(!tftRelayFrameReady);else drawRelayTftScreen(false);}
  else{if(!tftMusicFrameReady||musicUiRedrawPending)drawMusicTftScreen(!tftMusicFrameReady);else drawMusicTftScreen(false);}
  musicUiRedrawPending=false;
}

void initializeAudioSubsystem(){
  Wire.begin(RTC_SDA,RTC_SCL);rtcAvailable=rtc.begin();
  if(rtcAvailable){Serial.println("[RTC] DS3231 detected");if(!rtc.lostPower()){DateTime rt=rtc.now();setSystemClockFromDateTime(rt);clockValid=true;}else{clockValid=false;Serial.println("[RTC] Lost power; set date/time from Music tab");}}
  else{clockValid=false;Serial.println("[RTC] DS3231 not detected; browser time is temporary");}
  if(!sdReady)Serial.println("[AUDIO] SD unavailable; player disabled");else{loadAlarmsFromSD();loadEQSettings();}loadJoystickConfig();
#if JOY_ENABLED
  pinMode(JOY_SW_PIN,INPUT_PULLUP);analogReadResolution(12);delay(60);uint32_t sx=0,sy=0;for(int i=0;i<24;i++){sx+=analogRead(JOY_X_PIN);sy+=analogRead(JOY_Y_PIN);delay(2);}joyCenterX=sx/24;joyCenterY=sy/24;Serial.printf("[JOY] Calibrated X=%d Y=%d\n",joyCenterX,joyCenterY);
#endif
  currentFolder="/";if(sdReady){buildPlaylist();rebuildMp3PathsCache();}if(playlistCount>0)currentIndex=0;
  if(currentIndex>=0&&currentIndex<playlistCount)currentTrack=playlist[currentIndex];
  musicUiRedrawPending=true;tftMusicFrameReady=false;tftRelayFrameReady=false;Serial.printf("[AUDIO] I2S pins BCLK=%d LRC=%d DOUT=%d | %d MP3 files\n",I2S_BCLK,I2S_LRC,I2S_DOUT,playlistCount);
}

void togglePlayPause(){AudioCommand c={};c.type=AC_TOGGLE;if(!queueAudioCommand(c))Serial.println("[JOY] Audio command queue full");}
void selectJoystickAction(uint8_t action){
  AudioCommand c={};
  switch(action){
    case 0:case 1:{int base=currentIndex<0?0:currentIndex;int next=base;if(playlistCount>0){if(action==0)next=(base-1+playlistCount)%playlistCount;else next=(base+1)%playlistCount;c.type=AC_SELECT_INDEX;c.value=next;}else return;break;}
    case 2:case 3:{portENTER_CRITICAL(&volumeTargetMux);joystickVolumeTarget=constrain(joystickVolumeTarget+(action==3?0.01f:-0.01f),0.0f,1.2f);c.type=AC_SET_VOLUME;c.gain=joystickVolumeTarget;portEXIT_CRITICAL(&volumeTargetMux);break;}
    case 4:c.type=AC_TOGGLE;break;case 5:c.type=AC_STOP;break;case 6:return;default:return;
  }
  if(!queueAudioCommand(c))Serial.println("[JOY] Audio command queue full");
}
void queueRelayToggle(uint8_t idx){uint8_t bit=(uint8_t)(1U<<idx);uint8_t mask=(uint8_t)manualRelayMask;uint8_t over=(uint8_t)manualRelayOverrideMask;bool state=(relayEffectiveMask&bit)!=0;mask=state?(uint8_t)(mask&~bit):(uint8_t)(mask|bit);over=(uint8_t)(over|bit);manualRelayMask=mask;manualRelayOverrideMask=over;}

void processJoystick(){
#if JOY_ENABLED
  uint32_t now=millis();if(now-joyLastActionMs<JOY_SAMPLE_INTERVAL_MS)return;joyLastActionMs=now;
  int32_t sx=0,sy=0;for(int i=0;i<4;i++){sx+=analogRead(JOY_X_PIN);sy+=analogRead(JOY_Y_PIN);}int x=sx/4,y=sy/4,dx=x-joyCenterX,dy=y-joyCenterY,ax=abs(dx),ay=abs(dy);
  int dir=0;if(ax>=JOY_ACTIVATE_DELTA_X||ay>=JOY_ACTIVATE_DELTA_Y){if(ax>=JOY_ACTIVATE_DELTA_X&&(ay<JOY_ACTIVATE_DELTA_Y||ax>=ay))dir=dx<0?-1:1;else dir=dy<0?2:3;}
  bool neutral=ax<=JOY_RELEASE_DELTA_X&&ay<=JOY_RELEASE_DELTA_Y;
  if(dir||digitalRead(JOY_SW_PIN)==LOW)wakeTftDisplay();
  if(neutral){if(!joyNeutralSinceMs)joyNeutralSinceMs=now;if(now-joyNeutralSinceMs>=JOY_NEUTRAL_STABLE_MS){joyLastDirection=0;joyCandidateDirection=0;joyCandidateSinceMs=0;}}else joyNeutralSinceMs=0;
  if(dir&&joyLastDirection==0){if(dir!=joyCandidateDirection){joyCandidateDirection=dir;joyCandidateSinceMs=now;}else if(now-joyCandidateSinceMs>=JOY_DIRECTION_STABLE_MS){joyLastDirection=dir;joyCandidateDirection=0;joyCandidateSinceMs=0;
    if(tftMenuState==1){if(dir==2)tftMenuSelection=(tftMenuSelection+3)%4;else if(dir==3)tftMenuSelection=(tftMenuSelection+1)%4;musicUiRedrawPending=true;}
    else if(tftMenuState==2){if(dir==2)displayBrightness=constrain((int)displayBrightness+5,5,255);else if(dir==3)displayBrightness=constrain((int)displayBrightness-5,5,255);else if(dir==-1)displayTimeoutMinutes=constrain((int)displayTimeoutMinutes-1,1,120);else if(dir==1)displayTimeoutMinutes=constrain((int)displayTimeoutMinutes+1,1,120);applyTftBrightness(displayBrightness);musicUiRedrawPending=true;}
    else if(tftMenuState==3){if(alarmCount>0){if(dir==2)tftAlarmSelection=(tftAlarmSelection+alarmCount-1)%alarmCount;else if(dir==3)tftAlarmSelection=(tftAlarmSelection+1)%alarmCount;}musicUiRedrawPending=true;}
    else if(tftMenuState==4){musicUiRedrawPending=true;}
    else if(tftMenuState==5){if(dir==2)tftPublicResetChoice=0;else if(dir==3)tftPublicResetChoice=1;musicUiRedrawPending=true;}
    else if(relayTftPage){uint8_t row=relayTftSelection/4,col=relayTftSelection%4;if(dir==-1)col=(col+3)%4;else if(dir==1)col=(col+1)%4;else if(dir==2||dir==3)row=1-row;relayTftSelection=(uint8_t)(row*4+col);musicUiRedrawPending=true;}
    else{int gi=(dir==2?0:dir==3?1:dir==-1?2:3);uint8_t a=joyActionMap[gi];selectJoystickAction(a);joyVolumeHoldSinceMs=(a==2||a==3)?now:0;joyVolumeRepeatMs=0;musicUiRedrawPending=true;}
    Serial.printf("[JOY] dir=%d x=%d y=%d\n",dir,x,y);
  }}else if(!dir){joyCandidateDirection=0;joyCandidateSinceMs=0;}
  if(!tftMenuState&&!relayTftPage&&joyLastDirection&&dir==joyLastDirection){int gi=joyLastDirection==2?0:joyLastDirection==3?1:joyLastDirection==-1?2:3;uint8_t a=joyActionMap[gi];if(a==2||a==3){if(!joyVolumeHoldSinceMs){joyVolumeHoldSinceMs=now;joyVolumeRepeatMs=0;}if(now-joyVolumeHoldSinceMs>=JOY_VOLUME_HOLD_DELAY_MS&&(!joyVolumeRepeatMs||now-joyVolumeRepeatMs>=JOY_VOLUME_REPEAT_MS)){portENTER_CRITICAL(&volumeTargetMux);joystickVolumeTarget=constrain(joystickVolumeTarget+(a==3?JOY_VOLUME_STEP:-JOY_VOLUME_STEP),0.0f,1.2f);float target=joystickVolumeTarget;portEXIT_CRITICAL(&volumeTargetMux);AudioCommand c={};c.type=AC_SET_VOLUME;c.gain=target;queueAudioCommand(c);joyVolumeRepeatMs=now;}}}
  if(!dir&&neutral){joyVolumeHoldSinceMs=0;joyVolumeRepeatMs=0;}
  bool swDown=digitalRead(JOY_SW_PIN)==LOW;if(swDown&&!joySwitchWasDown){joyButtonDownAt=now;joyButtonHandled=false;}
  if(swDown&&!joyButtonHandled&&tftMenuState&&tftBackGesture==1&&now-joyButtonDownAt>=1200){if(tftMenuState==2)saveDisplaySettings();tftMenuState=(tftMenuState==1)?0:1;joyButtonHandled=true;joyClickCount=0;tftMenuFrameReady=false;musicUiRedrawPending=true;}
  if(!swDown&&joySwitchWasDown&&!joyButtonHandled&&now-joyButtonDownAt>35){if(joyClickCount==0)joyFirstClickMs=now;if(joyClickCount<4&&now-joyFirstClickMs<=JOY_CLICK_WINDOW_MS)joyClickCount++;joyLastClickMs=now;}
  if(!swDown&&joyClickCount&&now-joyLastClickMs>=JOY_SINGLE_CLICK_DELAY_MS){uint8_t clicks=joyClickCount;bool inWindow=(joyLastClickMs-joyFirstClickMs)<=JOY_CLICK_WINDOW_MS;joyClickCount=0;
    if(clicks==3&&inWindow){if(tftMenuState==0){tftMenuState=1;tftMenuSelection=0;}else if(tftBackGesture==0){if(tftMenuState==2)saveDisplaySettings();if(tftMenuState==1)tftMenuState=0;else tftMenuState=1;}if(tftMenuState||clicks==3){tftMenuFrameReady=false;musicUiRedrawPending=true;}}
    else if(clicks>=4&&inWindow&&!tftMenuState){relayTftPage=!relayTftPage;if(relayTftPage){relayTftSelection=0;tftRelayFrameReady=false;}else{tftMusicFrameReady=false;}musicUiRedrawPending=true;joyVolumeHoldSinceMs=0;joyVolumeRepeatMs=0;}
    else if(clicks==1&&tftMenuState==1){if(tftMenuSelection==0)tftMenuState=2;else if(tftMenuSelection==1)tftMenuState=3;else if(tftMenuSelection==2)tftMenuState=4;else tftMenuState=0;tftMenuFrameReady=false;musicUiRedrawPending=true;}
    else if(clicks==1&&tftMenuState==2){displayAlwaysOn=!displayAlwaysOn;saveDisplaySettings();if(displayAlwaysOn)wakeTftDisplay();musicUiRedrawPending=true;}
    else if(clicks==1&&tftMenuState==3&&sdReady&&alarmCount>0){if(sdMutex)xSemaphoreTake(sdMutex,portMAX_DELAY);if(alarmMutex)xSemaphoreTake(alarmMutex,portMAX_DELAY);int ix=tftAlarmSelection;bool old=alarms[ix].enabled;alarms[ix].enabled=!old;bool conflict=false;if(alarms[ix].enabled){for(int k=0;k<alarmCount;k++)if(k!=ix&&alarms[k].enabled&&alarms[ix].file.length()&&alarms[k].file.length()&&schedulesOverlap(alarms[ix],alarms[k])){conflict=true;break;}}if(conflict||!saveAlarmsToSD())alarms[ix].enabled=old;if(alarmMutex)xSemaphoreGive(alarmMutex);if(sdMutex)xSemaphoreGive(sdMutex);musicUiRedrawPending=true;}
    else if(clicks==1&&tftMenuState==4){tftMenuState=1;musicUiRedrawPending=true;}
    else if(clicks==1&&tftMenuState==5){
      if(tftPublicResetChoice==1&&publicResetRequested){adminCount=whiteCount=blackCount=0;whiteFilterEnabled=false;blackFilterEnabled=false;adminSessionToken="";saveSec();publicResetRequested=false;secLog("PUBLIC_RESET_CONFIRMED");}
      else{publicResetRequested=false;secLog("PUBLIC_RESET_CANCELLED");}
      tftMenuState=1;musicUiRedrawPending=true;
    }
    else if(clicks==1&&!tftMenuState){if(relayTftPage)queueRelayToggle(relayTftSelection);else selectJoystickAction(joyActionMap[4]);musicUiRedrawPending=true;}
    tftMenuFrameReady=false;
  }
  joySwitchWasDown=swDown;
#endif
}

void processAudioCommands()
{
  if(!audioCommandQueue) return;
  AudioCommand c;
  uint8_t processed=0;
  while(processed<8 && xQueueReceive(audioCommandQueue,&c,0)==pdTRUE)
  {
    // در طول آپلود هیچ فرمانی اجازه‌ی شروع مجدد پخش یا دسترسی decoder
    // به SD را ندارد. پس از پایان آپلود، کاربر می‌تواند دستی پخش را آغاز کند.
    if(uploadActive && c.type!=AC_STOP)
    {
      if(c.acknowledge && audioCommandAck)xSemaphoreGive(audioCommandAck);
      ++processed;
      continue;
    }
    switch(c.type)
    {
      case AC_PLAY:
        if(paused){if(audioOutput&&audioOutput->begin()){paused=false;playing=true;}}
        else if(!playing) playCurrent();
        break;
      case AC_PAUSE:
        if(playing&&mp3){if(audioOutput)audioOutput->stop();paused=true;playing=false;}
        break;
      case AC_STOP: stopAudio(); break;
      case AC_NEXT: nextTrack(); break;
      case AC_PREVIOUS: previousTrack(); break;
      case AC_PLAY_INDEX:
        if(c.value>=0&&c.value<playlistCount){currentIndex=c.value;playCurrent();}
        break;
      case AC_SELECT_INDEX:
        if(c.value>=0&&c.value<playlistCount){stopAudio();currentIndex=c.value;currentTrack=playlist[currentIndex];trackDurationMs=0;seekBaseMs=0;musicUiRedrawPending=true;}
        break;
      case AC_SEEK:
        if(c.path[0]) startTrack(String(c.path),c.bytePosition);
        break;
      case AC_TOGGLE:
        if(playing&&mp3){if(audioOutput)audioOutput->stop();paused=true;playing=false;}
        else if(paused){if(audioOutput&&audioOutput->begin()){paused=false;playing=true;}}
        else if(currentIndex>=0&&currentIndex<playlistCount)playCurrent();
        break;
      case AC_SET_VOLUME:
        volumeGain=constrain(c.gain,0.0f,1.2f);
        portENTER_CRITICAL(&volumeTargetMux); joystickVolumeTarget=volumeGain; portEXIT_CRITICAL(&volumeTargetMux);
        if(audioOutput) audioOutput->SetGain(volumeGain);
        break;
      case AC_ALARM:
        if(uploadActive || !safePath(String(c.path)) || !isMP3(String(c.path)) || !SD.exists(String(c.path))) break;
        volumeBeforeAlarm=volumeGain;volumeGain=constrain(c.gain,0.0f,1.2f);portENTER_CRITICAL(&volumeTargetMux);joystickVolumeTarget=volumeGain;portEXIT_CRITICAL(&volumeTargetMux);alarmPlaybackPath=String(c.path);
        alarmRepeatsRemaining=c.repeats;activeAlarmId=(uint32_t)c.value;alarmPlaybackActive=true;
        Serial.printf("[ALARM] Firing id=%lu repeat=%u gain=%.2f\n",(unsigned long)activeAlarmId,(unsigned)alarmRepeatsRemaining,volumeGain);
        if(!startTrack(alarmPlaybackPath)){alarmPlaybackActive=false;alarmRepeatsRemaining=0;activeAlarmId=0;volumeGain=volumeBeforeAlarm;portENTER_CRITICAL(&volumeTargetMux);joystickVolumeTarget=volumeGain;portEXIT_CRITICAL(&volumeTargetMux);}
        break;
    }
    if(c.acknowledge && audioCommandAck)xSemaphoreGive(audioCommandAck);
    ++processed;
  }
}

void serviceAudio()
{
  // Keep a failed SD-lock attempt short: the dedicated audio task retries
  // on its next 1 ms cycle instead of pausing decoder service for 40 ms.
  if(sdMutex && xSemaphoreTake(sdMutex,pdMS_TO_TICKS(2))!=pdTRUE) return;
  processAudioCommands();
  if(playbackSpeedChangePending){
    if(playing&&!paused){seekBaseMs+=(uint32_t)((millis()-trackStartedMs)*playbackSpeed);trackStartedMs=millis();}
    playbackSpeed=requestedPlaybackSpeed;
    if(audioOutput)audioOutput->SetPlaybackSpeed(playbackSpeed);
    playbackSpeedChangePending=false;
  }
  if(eqChangePending){eqBass=requestedBass;eqMid=requestedMid;eqTreble=requestedTreble;if(audioOutput)audioOutput->SetEQ(eqBass,eqMid,eqTreble,eqEnabled);eqChangePending=false;saveEQSettings();}
  if(playing&&!paused&&mp3){
    if(!mp3->isRunning()){
      Serial.println("[AUDIO] Decoder stopped unexpectedly");
      if(!audioRecoveryUsed&&currentTrack.length()&&SD.exists(currentTrack)){
        String p=currentTrack;uint32_t pos=seekBaseMs;if(trackDurationMs)pos+=millis()-trackStartedMs;if(trackDurationMs&&pos>=trackDurationMs)pos=trackDurationMs>1500?trackDurationMs-1500:0;
        File f=SD.open(p,FILE_READ);uint32_t sz=f?f.size():0;if(f)f.close();uint32_t seek=(sz&&trackDurationMs)?(uint32_t)(((uint64_t)pos*sz)/trackDurationMs):0;
        audioRecoveryUsed=true;audioRecoveryStartInProgress=true;bool ok=startTrack(p,seek);audioRecoveryStartInProgress=false;if(!ok)stopAudio(true);
      }else stopAudio(true);
    }else if(!mp3->loop()){audioRecoveryUsed=false;trackFinished();}
  }
  if(sdMutex)xSemaphoreGive(sdMutex);
}


// وب‌سرور در Task مستقل اجرا می‌شود تا پردازش درخواست‌های HTTP
// از حلقه کنترل جوی‌استیک و زمان‌بندی جدا بماند.
void webTask(void* parameter)
{
  (void)parameter;
  for(;;)
  {
    webServer.handleClient();secProcess();secWifiRestart();
    vTaskDelay(pdMS_TO_TICKS(1));
  }
}

void controlTask(void* parameter)
{
  for(;;)
  {
    // فقط در صورت شکست ساخت Web Task، وب‌سرور موقتاً از این Task سرویس می‌گیرد.
    if(!webTaskHandle){webServer.handleClient();secProcess();secWifiRestart();}

    // منطق جوی‌استیک به playlist دسترسی دارد؛ فقط بخش کوتاه پردازش
    // زیر قفل است. رسم TFT بعد از آزاد شدن قفل انجام می‌شود.
    if(sdMutex)xSemaphoreTake(sdMutex,portMAX_DELAY);
    processJoystick();
    checkAlarms();
    if(sdMutex)xSemaphoreGive(sdMutex);
    if(publicResetRequested&&tftMenuState!=5){tftMenuState=5;tftPublicResetChoice=0;tftMenuFrameReady=false;wakeTftDisplay();musicUiRedrawPending=true;}
    serviceTftUi();

    if(rtcAvailable&&millis()-lastRtcRefresh>60000)
    {
      lastRtcRefresh=millis();
      DateTime rt=rtc.now();
      setSystemClockFromDateTime(rt);
      clockValid=true;
    }
    vTaskDelay(pdMS_TO_TICKS(1));
  }
}

// Dedicated high-priority decoder task on Core 1. The Arduino loop task no
// longer shares decoder time with other loop work; all MP3/I2S servicing stays
// in this single owner task.
void audioTask(void* parameter)
{
  (void)parameter;
  for(;;)
  {
    serviceAudio();
    vTaskDelay(pdMS_TO_TICKS(1));
  }
}

// ============================================================
// SETUP
// ============================================================

void setup()
{
  Serial.begin(
    115200
  );

  delay(
    500
  );

  Serial.println();

  Serial.println(
    "========================================"
  );

  Serial.println(
    " PADHANIS AUDIO CONTROLLER"
  );

  Serial.println(
    " LOCAL AUDIO AND RELAY CONTROL"
  );

  Serial.println(
    " RTC SCHEDULER ENABLED"
  );

  Serial.println(
    "========================================"
  );

  // ----------------------------------------------------------
  // TFT
  // ----------------------------------------------------------

  setupTft();

  // ----------------------------------------------------------
  // SD CARD - reuse the exact tested wiring
  // ----------------------------------------------------------

  setupStorage();
  initializeAudioSubsystem();
  alarmMutex=xSemaphoreCreateMutex();
  audioCommandQueue=xQueueCreate(12,sizeof(AudioCommand));
  audioCommandAck=xSemaphoreCreateBinary();
  sdMutex=xSemaphoreCreateMutex();
  displaySettingsMutex=xSemaphoreCreateMutex();
  if(!audioCommandQueue||!audioCommandAck||!sdMutex||!displaySettingsMutex) Serial.println("[RTOS] ERROR: audio queue/SD mutex allocation failed");
  RelayWire.begin(RELAY_SDA_PIN,RELAY_SCL_PIN,100000);
  RelayWire.beginTransmission(RELAY_PCF_ADDRESS);
  RelayWire.write((uint8_t)0xFF);
  if(RelayWire.endTransmission()==0){lastRelayOutput=0xFF;relayOutputKnown=true;}
  else Serial.println("[RELAY] PCF8574 not detected at 0x20");
  if(sdReady) loadRelayNames();
  if(alarmMutex) xTaskCreatePinnedToCore(relaySchedulerTask,"relayScheduler",4096,nullptr,2,&relayTaskHandle,0);

  // ----------------------------------------------------------
  // WiFi Access Point
  // ----------------------------------------------------------

  loadSec();apStationQueue=xQueueCreate(12,sizeof(PendingApStation));WiFi.onEvent(secEvent);
  WiFi.mode(WIFI_AP);WiFi.setSleep(false);
  bool apStarted = WiFi.softAP(wifiSsid.c_str(), wifiPassword.c_str(), 6, false, 4);

  if (apStarted)
  {
    Serial.println(
      "[WIFI] AP started"
    );

    Serial.print(
      "[WIFI] SSID: "
    );

    Serial.println(
      wifiSsid
    );

    Serial.print(
      "[WIFI] IP: "
    );

    Serial.println(
      WiFi.softAPIP()
    );
  }
  else
  {
    Serial.println(
      "[WIFI] AP START FAILED"
    );
  }

  // ----------------------------------------------------------
  // Web server
  // ----------------------------------------------------------

  setupWebServer();

  Serial.println();
  Serial.println("[READY] Web task: Core 0 | Control task: Core 0 | High-priority audio task: Core 1");
  if(audioCommandQueue&&audioCommandAck&&sdMutex)
  {
    BaseType_t audioOk=xTaskCreatePinnedToCore(audioTask,"audioTask",8192,nullptr,5,&audioTaskHandle,1);
    if(audioOk!=pdPASS){audioTaskHandle=nullptr;Serial.println("[RTOS] ERROR: audio task creation failed; loop fallback will be used");}

    // وب‌سرور اول ساخته می‌شود؛ در صورت شکست، controlTask مسیر جایگزین دارد.
    BaseType_t webOk=xTaskCreatePinnedToCore(webTask,"webTask",8192,nullptr,1,&webTaskHandle,0);
    if(webOk!=pdPASS){webTaskHandle=nullptr;Serial.println("[RTOS] ERROR: web task creation failed; control task fallback enabled");}

    BaseType_t controlOk=xTaskCreatePinnedToCore(controlTask,"controlTask",8192,nullptr,2,&controlTaskHandle,0);
    if(controlOk!=pdPASS)Serial.println("[RTOS] ERROR: control task creation failed");
  }

  Serial.println("[READY] Connect to WiFi:");

  Serial.println(
    wifiSsid
  );

  Serial.println(
    "Open: http://192.168.4.1"
  );

  Serial.println();
}

// ============================================================
// LOOP
// ============================================================

void processSerialSecurityRecovery(){
  static String command;
  while(Serial.available()){
    char c=(char)Serial.read();
    if(c=='\r')continue;
    if(c=='\n'){
      command.trim();
      if(command=="PADHANIS_PUBLIC_RESET"){
        adminCount=whiteCount=blackCount=0;whiteFilterEnabled=false;blackFilterEnabled=false;adminSessionToken="";
        if(saveSec())Serial.println("[SECURITY] Serial recovery completed; Wi-Fi credentials preserved.");
        else Serial.println("[SECURITY] Serial recovery failed: NVS write error.");
      }
      command="";
    }else if(command.length()<48)command+=c;
  }
}
void loop()
{
  processSerialSecurityRecovery();
  // Fallback only if the dedicated audio task could not be created.
  if(!audioTaskHandle) serviceAudio();
  delay(1);
}
