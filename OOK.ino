#include <Arduino.h>
#include <stdint.h>

// Shared project types are defined in this sketch so this project can be
// compiled from a single INO file without a separate local header.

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

enum AudioCommandType : uint8_t
{
  AC_PLAY, AC_PAUSE, AC_STOP, AC_NEXT, AC_PREVIOUS, AC_PLAY_INDEX,
  AC_SEEK, AC_TOGGLE, AC_ALARM, AC_SET_VOLUME, AC_SELECT_INDEX
};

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
#include <WiFi.h>
#include <Preferences.h>
#include <WebServer.h>
#include <SPI.h>
#include <SD.h>
#include <TFT_eSPI.h>
#include <esp_wifi.h>
#include <esp_wifi_ap_get_sta_list.h>
#include <ctype.h>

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

// This TFT module is wired/configured with red and blue channels reversed.
// Convert every built-in RGB565 palette color at compile time, and apply the
// same conversion to dynamically sampled colors below.
static constexpr uint16_t padhanisSwap565(uint16_t c) {
  return (uint16_t)(((c & 0x001F) << 11) | (c & 0x07E0) | ((c & 0xF800) >> 11));
}
static constexpr uint16_t PADHANIS_ORIG_TFT_CYAN = TFT_CYAN;
static constexpr uint16_t PADHANIS_ORIG_TFT_DARKCYAN = TFT_DARKCYAN;
static constexpr uint16_t PADHANIS_ORIG_TFT_DARKGREEN = TFT_DARKGREEN;
static constexpr uint16_t PADHANIS_ORIG_TFT_DARKGREY = TFT_DARKGREY;
static constexpr uint16_t PADHANIS_ORIG_TFT_GREEN = TFT_GREEN;
static constexpr uint16_t PADHANIS_ORIG_TFT_LIGHTGREY = TFT_LIGHTGREY;
static constexpr uint16_t PADHANIS_ORIG_TFT_WHITE = TFT_WHITE;
static constexpr uint16_t PADHANIS_ORIG_TFT_YELLOW = TFT_YELLOW;
#undef TFT_CYAN
#define TFT_CYAN padhanisSwap565(PADHANIS_ORIG_TFT_CYAN)
#undef TFT_DARKCYAN
#define TFT_DARKCYAN padhanisSwap565(PADHANIS_ORIG_TFT_DARKCYAN)
#undef TFT_DARKGREEN
#define TFT_DARKGREEN padhanisSwap565(PADHANIS_ORIG_TFT_DARKGREEN)
#undef TFT_DARKGREY
#define TFT_DARKGREY padhanisSwap565(PADHANIS_ORIG_TFT_DARKGREY)
#undef TFT_GREEN
#define TFT_GREEN padhanisSwap565(PADHANIS_ORIG_TFT_GREEN)
#undef TFT_LIGHTGREY
#define TFT_LIGHTGREY padhanisSwap565(PADHANIS_ORIG_TFT_LIGHTGREY)
#undef TFT_WHITE
#define TFT_WHITE padhanisSwap565(PADHANIS_ORIG_TFT_WHITE)
#undef TFT_YELLOW
#define TFT_YELLOW padhanisSwap565(PADHANIS_ORIG_TFT_YELLOW)


// Explicit declaration retained for the TFT redraw flag used by later helpers.
extern bool musicUiRedrawPending;

// Explicit declarations: these handlers/settings helpers are defined later
// in the sketch, after setupTft()/setupWebServer().
static void loadDeviceTftColors();
static void setTftBacklight(bool on);
static void applyTftBrightness();
static void physicalMenuChange(int dir);
static void wakeTftDisplay();
static void serviceTftPower();
void handleApiJoystick();
static void handleApiJoySensitivity();
static void handleApiJoystickProfiles();
static void startPhysicalConfirmation(uint8_t kind,float gain=0.0f);
static bool performFactoryReset();
static bool requestPhysicalVolume(float gain);
static void loadManualRelayState();
static void saveManualRelayState();
static volatile bool factoryResetPending=false;
static uint32_t factoryResetGeneration=0;
static uint32_t physicalConfirmStartedMs=0;
static uint8_t physicalConfirmKind=0; // 1=high volume, 2=factory reset
static float physicalConfirmVolume=0.0f;
static bool highVolumeConfirmed=false;

// ============================================================
// TFT
// ============================================================

#define TFT_ROTATION 1

TFT_eSPI tft = TFT_eSPI();

// User-confirmed TFT backlight wiring: D2 = GPIO2.
#ifndef TFT_BACKLIGHT_PIN
  #define TFT_BACKLIGHT_PIN 2
#endif
Preferences displayPrefs;
static bool displayAlwaysOn = false;
static uint16_t displayTimeoutMinutes = 5;
static uint8_t displayBrightness = 180;
static uint8_t backGestureClicks = 3; // 2 or 3 joystick clicks
static bool displaySettingsLoaded = false;
static bool tftMusicFrameReady=false, tftRelayFrameReady=false;
static bool physicalMenuFrameReady=false;
static bool physicalMenuEditing=false;
static bool tftIsSleeping = false;
static volatile bool tftSettingsApplyPending = false;
static uint32_t lastValidJoystickActivityMs = 0;
static bool tftBrightnessSupported = (TFT_BACKLIGHT_PIN >= 0);
static const char* WEB_SECTION_IDS[7]={"home","player","alarms","files","today","settings","relays"};
static const char* WEB_SECTION_NAMES[7]={"خانه","پخش‌کننده","آلارم‌ها","فایل‌ها","برنامه امروز","تنظیمات","رله‌ها"};
static uint32_t webSectionTextColor[7]={0x5D4D2E,0x5D4D2E,0x5D4D2E,0x5D4D2E,0x5D4D2E,0x5D4D2E,0x5D4D2E};
static uint32_t webSectionBarColor[7]={0xEEE9DC,0xEEE9DC,0xEEE9DC,0xEEE9DC,0xEEE9DC,0xEEE9DC,0xEEE9DC};
static Preferences webThemePrefs;
static Preferences deviceThemePrefs;
static uint32_t deviceHeaderRgb=0x008B8B;
static uint32_t deviceBrandTextRgb=0xFFFFFF;
static uint16_t deviceHeader565=TFT_DARKCYAN;
static uint16_t deviceBrandText565=TFT_WHITE;

static uint8_t physicalBackDirection = 0; // 0=disabled, 1=UP, 2=DOWN, 3=LEFT, 4=RIGHT
static Preferences joyThresholdPrefs;
static portMUX_TYPE joyConfigMux = portMUX_INITIALIZER_UNLOCKED;
static uint16_t joyTriggerRaw[4] = {1100, 3000, 1100, 3000}; // UP, DOWN, LEFT, RIGHT
static uint16_t joyReleaseRaw[4] = {1648, 2448, 1648, 2448};
static bool joyDirectionEnabled[4] = {true,true,true,true};
static bool joyThresholdsLoaded = false;


static void setTftBacklight(bool on) {
#if TFT_BACKLIGHT_PIN >= 0
  pinMode(TFT_BACKLIGHT_PIN, OUTPUT);
  uint8_t level = on ? displayBrightness : 0;
  // This board uses active-HIGH backlight control on GPIO2.
  analogWrite(TFT_BACKLIGHT_PIN, level);
#else
  (void)on;
#endif
}
static void applyTftBrightness() {
  setTftBacklight(!tftIsSleeping && displayBrightness > 0);
}
static void loadDisplaySettings() {
  if (!displayPrefs.begin("padhanis", true)) return;
  displayAlwaysOn = displayPrefs.getBool("disp_aon", false);
  displayTimeoutMinutes = constrain(displayPrefs.getUShort("disp_tmo", 5), (uint16_t)1, (uint16_t)240);
  displayBrightness = max((uint8_t)25, displayPrefs.getUChar("disp_bri", 180));
  backGestureClicks = displayPrefs.getUChar("back_clk", 3);
  physicalBackDirection = displayPrefs.getUChar("back_dir", 0);
  displayPrefs.end();
  if (backGestureClicks != 2 && backGestureClicks != 3) backGestureClicks = 3;
  if (physicalBackDirection > 4) physicalBackDirection = 0;
  displaySettingsLoaded = true;
}
static bool saveDisplaySettings() {
  if (!displayPrefs.begin("padhanis", false)) return false;
  displayPrefs.putBool("disp_aon", displayAlwaysOn);
  displayPrefs.putUShort("disp_tmo", displayTimeoutMinutes);
  displayPrefs.putUChar("disp_bri", displayBrightness);
  displayPrefs.putUChar("back_clk", backGestureClicks);
  displayPrefs.putUChar("back_dir", physicalBackDirection);
  displayPrefs.end();
  return true;
}
static void wakeTftDisplay() {
  if (tftIsSleeping) {
    // Restore the controller from sleep before enabling its display output.
    tftIsSleeping = false;
    tft.writecommand(0x11); // SLPOUT
    delay(120);
    tft.writecommand(0x29); // DISPON
    delay(20);
    setTftBacklight(displayBrightness > 0);

    // Force a complete redraw after the controller leaves sleep mode.
    musicUiRedrawPending = true;
    tftMusicFrameReady = false;
    tftRelayFrameReady = false;
    physicalMenuFrameReady = false;
    Serial.println("[TFT] Wake recovery: SLPOUT + DISPON + full redraw");
  }
  lastValidJoystickActivityMs = millis();
}
static void serviceTftPower() {
  if (displayAlwaysOn || tftIsSleeping || !displayTimeoutMinutes) return;
  if (lastValidJoystickActivityMs && millis() - lastValidJoystickActivityMs >= (uint32_t)displayTimeoutMinutes * 60000UL) {
    tft.writecommand(0x28); // Turn panel pixels off first.
    delay(20);
    tftIsSleeping = true;
    setTftBacklight(false); // Then physically switch off the backlight.

  }
}


// ============================================================
// WIFI ACCESS POINT
// ============================================================

const char* AP_SSID = "ESP32-IMAGE-TEST";
const char* AP_PASS = "12345678";

WebServer webServer(80);

String wifiSsid="ESP32-IMAGE-TEST",wifiPassword="12345678";
Preferences securityPrefs;
String adminMacs[12],adminNames[12],adminSurnames[12],whiteMacs[24],blackMacs[24];uint8_t adminCount=0,whiteCount=0,blackCount=0;
String knownDeviceMacs[24],knownDeviceNames[24],knownDeviceTypes[24],knownDeviceRoles[24];uint16_t knownDevicePerms[24];uint8_t knownDeviceCount=0;
static const uint16_t SEC_PERM_AUDIO=1U,SEC_PERM_FILE_READ=2U,SEC_PERM_FILE_MANAGE=4U,SEC_PERM_ALARMS=8U,SEC_PERM_RELAYS=16U,SEC_PERM_SETTINGS=32U,SEC_PERM_NETWORK=64U,SEC_PERM_CLOCK=128U,SEC_PERM_ALL=255U,SEC_PERM_DEFAULT=31U;
String jsonEscape(String s);
void secLog(const char*e,String d); // Forward declaration: permission checks are defined before the logger.
String employeeMacs[24];uint8_t employeeCount=0;
String adminPassword="0000",adminSessionToken,adminSessionMac;bool adminSessionPersistent=false,whiteFilterEnabled=false,blackFilterEnabled=false;
uint32_t adminSessionUntil=0,wifiRestartAt=0;bool wifiRestartPending=false;
volatile bool publicResetRequested=false;
struct PendingApStation{uint8_t mac[6];uint16_t aid;};QueueHandle_t apStationQueue=nullptr;
String normMac(String m){m.trim();m.toUpperCase();m.replace("-",":");if(m.length()!=17)return "";for(int i=0;i<17;i++){if(i%3==2){if(m[i]!=':')return "";}else if(!isxdigit((unsigned char)m[i]))return "";}return m;}
String macText(const uint8_t*m){char b[18];snprintf(b,sizeof(b),"%02X:%02X:%02X:%02X:%02X:%02X",m[0],m[1],m[2],m[3],m[4],m[5]);return String(b);}
bool hasMac(String m,String*a,uint8_t n){for(int i=0;i<n;i++)if(a[i]==m)return true;return false;}
bool isAdmin(String m){return hasMac(m,adminMacs,adminCount);}
void removeMac(String m,String*a,uint8_t&n){for(int i=0;i<n;)if(a[i]==m){for(int j=i;j<n-1;j++)a[j]=a[j+1];a[--n]="";}else i++;}
void removeAdmin(String m){for(int i=0;i<adminCount;i++)if(adminMacs[i]==m){for(int j=i;j<adminCount-1;j++){adminMacs[j]=adminMacs[j+1];adminNames[j]=adminNames[j+1];adminSurnames[j]=adminSurnames[j+1];}adminCount--;adminMacs[adminCount]="";adminNames[adminCount]="";adminSurnames[adminCount]="";return;}}
void parseMacs(String raw,String*a,uint8_t&n,uint8_t mx){n=0;while(raw.length()&&n<mx){int p=raw.indexOf(',');String m=normMac(p<0?raw:raw.substring(0,p));if(p<0)raw="";else raw.remove(0,p+1);if(m.length()&&!hasMac(m,a,n))a[n++]=m;}}
bool saveSec(){
  if(!securityPrefs.begin("padhsec",false)) return false;
  // Preferences::putString() returns the string length; an empty string can
  // be stored successfully while returning 0. Verify key existence and value
  // instead of treating a zero-length value as a failed write.
  auto putChecked=[&](const char* key,const String& value)->bool {
    securityPrefs.putString(key,value);
    return securityPrefs.isKey(key) && securityPrefs.getString(key,"")==value;
  };
  String a,w,b;
  for(int i=0;i<adminCount;i++){if(i)a+=",";a+=adminMacs[i];}
  for(int i=0;i<whiteCount;i++){if(i)w+=",";w+=whiteMacs[i];}
  for(int i=0;i<blackCount;i++){if(i)b+=",";b+=blackMacs[i];}
  bool ok=true;
  ok=putChecked("admins",a)&&ok;
  ok=putChecked("white",w)&&ok;
  ok=putChecked("black",b)&&ok;
  String employees;for(int i=0;i<employeeCount;i++){if(i)employees+=",";employees+=employeeMacs[i];}ok=putChecked("employees",employees)&&ok;
  ok=putChecked("adminpw",adminPassword)&&ok;
  for(int i=0;i<adminCount;i++){String base="adm"+String(i);String nk=base+"name",sk=base+"surname";ok=putChecked(nk.c_str(),adminNames[i])&&ok;ok=putChecked(sk.c_str(),adminSurnames[i])&&ok;}
  securityPrefs.putBool("whiteOn",whiteFilterEnabled);
  securityPrefs.putBool("blackOn",blackFilterEnabled);
  ok=putChecked("ssid",wifiSsid)&&ok;
  ok=putChecked("wifipw",wifiPassword)&&ok;
  ok=securityPrefs.putUChar("kcount",knownDeviceCount)>0&&ok;
  for(int i=0;i<knownDeviceCount;i++){
    String keyBase="dev"+String(i);
    String macKey=keyBase+"mac";
    String nameKey=keyBase+"name";
    String typeKey=keyBase+"type";
    ok=putChecked(macKey.c_str(),knownDeviceMacs[i])&&ok;
    ok=putChecked(nameKey.c_str(),knownDeviceNames[i])&&ok;
    ok=putChecked(typeKey.c_str(),knownDeviceTypes[i])&&ok;String rk=keyBase+"role";ok=putChecked(rk.c_str(),knownDeviceRoles[i].length()?knownDeviceRoles[i]:"کاربر عادی")&&ok;ok=securityPrefs.putUShort((keyBase+"perm").c_str(),knownDevicePerms[i])>0&&ok;
  }
  securityPrefs.end();
  return ok;
}
void loadSec(){
  if(!securityPrefs.begin("padhsec",true)) return;
  parseMacs(securityPrefs.getString("admins",""),adminMacs,adminCount,12);
  for(int i=0;i<adminCount;i++){String base="adm"+String(i);String nk=base+"name",sk=base+"surname";adminNames[i]=securityPrefs.getString(nk.c_str(),"");adminSurnames[i]=securityPrefs.getString(sk.c_str(),"");}
  parseMacs(securityPrefs.getString("white",""),whiteMacs,whiteCount,24);
  parseMacs(securityPrefs.getString("black",""),blackMacs,blackCount,24);
  parseMacs(securityPrefs.getString("employees",""),employeeMacs,employeeCount,24);
  adminPassword=securityPrefs.getString("adminpw","0000");
  if(adminPassword.length()<4||adminPassword.length()>32)adminPassword="0000";
  whiteFilterEnabled=securityPrefs.getBool("whiteOn",false);
  blackFilterEnabled=securityPrefs.getBool("blackOn",false);
  wifiSsid=securityPrefs.getString("ssid",wifiSsid);
  wifiPassword=securityPrefs.getString("wifipw",wifiPassword);
  knownDeviceCount=min((uint8_t)24,securityPrefs.getUChar("kcount",0));
  for(int i=0;i<knownDeviceCount;i++){
    String keyBase="dev"+String(i);
    String macKey=keyBase+"mac";
    String nameKey=keyBase+"name";
    String typeKey=keyBase+"type";
    knownDeviceMacs[i]=normMac(securityPrefs.getString(macKey.c_str(),""));
    knownDeviceNames[i]=securityPrefs.getString(nameKey.c_str(),"");
    knownDeviceTypes[i]=securityPrefs.getString(typeKey.c_str(),"other");String rk=keyBase+"role";knownDeviceRoles[i]=securityPrefs.getString(rk.c_str(),"کاربر عادی");knownDevicePerms[i]=securityPrefs.getUShort((keyBase+"perm").c_str(),SEC_PERM_DEFAULT)&SEC_PERM_ALL;
    if(!knownDeviceMacs[i].length()){
      for(int j=i;j<knownDeviceCount-1;j++){
        knownDeviceMacs[j]=knownDeviceMacs[j+1];
        knownDeviceNames[j]=knownDeviceNames[j+1];
        knownDeviceTypes[j]=knownDeviceTypes[j+1];knownDeviceRoles[j]=knownDeviceRoles[j+1];knownDevicePerms[j]=knownDevicePerms[j+1];
      }
      knownDeviceCount--;
      i--;
    }
  }
  securityPrefs.end();
  if(whiteFilterEnabled&&blackFilterEnabled)blackFilterEnabled=false;
  for(int i=0;i<adminCount;i++){
    removeMac(adminMacs[i],whiteMacs,whiteCount);
    removeMac(adminMacs[i],blackMacs,blackCount);
  }
}
String secClientMac(){wifi_sta_list_t st={};wifi_sta_mac_ip_list_t ips={};if(esp_wifi_ap_get_sta_list(&st)!=ESP_OK||esp_wifi_ap_get_sta_list_with_ip(&st,&ips)!=ESP_OK)return "";String rip=webServer.client().remoteIP().toString();for(int i=0;i<ips.num;i++)if(ips.sta[i].ip.addr&&IPAddress(ips.sta[i].ip.addr).toString()==rip)return macText(ips.sta[i].mac);return "";}
uint16_t secPermissionsForMac(String mac){if(isAdmin(mac))return SEC_PERM_ALL;if(!hasMac(mac,employeeMacs,employeeCount))return SEC_PERM_DEFAULT;for(int i=0;i<knownDeviceCount;i++)if(knownDeviceMacs[i]==mac)return knownDevicePerms[i];return SEC_PERM_DEFAULT;}
bool needPermission(uint16_t p){if(adminOK()){if(!adminSessionPersistent)adminSessionUntil=millis()+1800000UL;return true;}String m=secClientMac();if(m.length()&&(secPermissionsForMac(m)&p)==p)return true;webServer.send(403,"application/json","{\"ok\":false,\"error\":\"permission_denied\"}");secLog("PERMISSION_DENIED",m);return false;}
bool adminOK(){String clientMac=secClientMac();return clientMac.length()&&clientMac==adminSessionMac&&webServer.hasHeader("X-Admin-Token")&&webServer.header("X-Admin-Token")==adminSessionToken&&adminSessionToken.length()&&(adminSessionPersistent||(int32_t)(adminSessionUntil-millis())>0);}
bool needAdmin(){if(adminOK()){if(!adminSessionPersistent)adminSessionUntil=millis()+1800000UL;return true;}webServer.send(401,"application/json","{\"ok\":false,\"error\":\"admin_required\"}");return false;}
void secLog(const char*e,String d=""){(void)d;Serial.printf("[SECURITY] %s\n",e); }
bool secIsConnectedMac(String m){wifi_sta_list_t st={};if(esp_wifi_ap_get_sta_list(&st)!=ESP_OK)return false;for(int i=0;i<st.num;i++)if(macText(st.sta[i].mac)==m)return true;return false;}
void secIssueToken(String mac,bool persistent=false){char t[17];snprintf(t,sizeof(t),"%08lX%08lX",(unsigned long)esp_random(),(unsigned long)esp_random());adminSessionToken=t;adminSessionMac=normMac(mac);adminSessionPersistent=persistent;adminSessionUntil=persistent?0:millis()+1800000UL;}
void secAutoLogin(){String m=secClientMac();if(!m.length()||!isAdmin(m)){webServer.send(403,"application/json","{\"ok\":false,\"error\":\"device_not_admin\"}");return;}secIssueToken(m,true);webServer.send(200,"application/json","{\"ok\":true,\"token\":\""+adminSessionToken+"\"}");}
void secLogin(){String m=normMac(webServer.arg("mac")),p=webServer.arg("password");bool remember=webServer.arg("remember")=="1";if(!secIsConnectedMac(m)){secLog("LOGIN_FAILED_NOT_CONNECTED",m);webServer.send(403,"application/json","{\"ok\":false,\"error\":\"device_not_connected\"}");return;}if(!isAdmin(m)){secLog("LOGIN_FAILED_NOT_ADMIN",m);webServer.send(403,"application/json","{\"ok\":false,\"error\":\"device_not_admin\"}");return;}if(p!=adminPassword){secLog("LOGIN_FAILED_PASSWORD",m);webServer.send(403,"application/json","{\"ok\":false,\"error\":\"wrong_admin_password\"}");return;}int ai=-1;for(int z=0;z<adminCount;z++)if(adminMacs[z]==m){ai=z;break;}String n=webServer.arg("name"),sn=webServer.arg("surname");n.trim();sn.trim();if(ai>=0){if(!adminNames[ai].length()&&n.length())adminNames[ai]=n;if(!adminSurnames[ai].length()&&sn.length())adminSurnames[ai]=sn;saveSec();}secIssueToken(m,remember);webServer.send(200,"application/json","{\"ok\":true,\"token\":\""+adminSessionToken+"\"}");}
void secEnroll(){String m=normMac(webServer.arg("mac")),p=webServer.arg("password"),name=webServer.arg("name"),surname=webServer.arg("surname");bool remember=webServer.arg("remember")=="1";name.trim();surname.trim();bool first=(adminCount==0);if(!m.length()||!secIsConnectedMac(m)){webServer.send(403,"application/json","{\"ok\":false,\"error\":\"device_not_connected\"}");return;}if(!name.length()||name.length()>40||surname.length()>40){webServer.send(400,"application/json","{\"ok\":false,\"error\":\"admin_name_required\"}");return;}if(p.length()<4||p.length()>32){webServer.send(400,"application/json","{\"ok\":false,\"error\":\"invalid_admin_password\"}");return;}if(!first&&p!=adminPassword){webServer.send(403,"application/json","{\"ok\":false,\"error\":\"wrong_security_password\"}");return;}if(isAdmin(m)){webServer.send(409,"application/json","{\"ok\":false,\"error\":\"already_admin\"}");return;}if(adminCount>=12){webServer.send(507,"application/json","{\"ok\":false,\"error\":\"admin_limit\"}");return;}String oldPassword=adminPassword;if(first)adminPassword=p;adminMacs[adminCount]=m;adminNames[adminCount]=name;adminSurnames[adminCount]=surname;adminCount++;removeMac(m,whiteMacs,whiteCount);removeMac(m,blackMacs,blackCount);if(!saveSec()){adminPassword=oldPassword;adminCount--;adminMacs[adminCount]="";adminNames[adminCount]="";adminSurnames[adminCount]="";webServer.send(500,"application/json","{\"ok\":false,\"error\":\"save_failed\"}");return;}if(first){secIssueToken(m,remember);secLog("FIRST_ADMIN_ENROLLED",m);webServer.send(200,"application/json","{\"ok\":true,\"token\":\""+adminSessionToken+"\"}");}else{secLog("ADMIN_ADDED",m);webServer.send(200,"application/json","{\"ok\":true}");}}
void secPassword(){if(!needAdmin())return;String a=webServer.arg("current"),b=webServer.arg("next");if(a!=adminPassword||b.length()<4||b.length()>32||b!=webServer.arg("repeat")){webServer.send(400,"application/json","{\"ok\":false,\"error\":\"invalid_password_change\"}");return;}if(!securityPrefs.begin("padhsec",false)){webServer.send(500,"application/json","{\"ok\":false,\"error\":\"storage_unavailable\"}");return;}size_t written=securityPrefs.putString("adminpw",b);String check=securityPrefs.getString("adminpw","");securityPrefs.end();if(!written||check!=b){webServer.send(500,"application/json","{\"ok\":false,\"error\":\"storage_write_failed\"}");return;}adminPassword=b;webServer.send(200,"application/json","{\"ok\":true}");}
void secAdminDelete(){if(!needAdmin())return;String m=normMac(webServer.arg("mac"));if(!isAdmin(m)||adminCount<=1){webServer.send(409,"application/json","{\"ok\":false,\"error\":\"last_admin_protected\"}");return;}removeAdmin(m);if(!saveSec()){webServer.send(500,"application/json","{\"ok\":false}");return;}webServer.send(200,"application/json","{\"ok\":true}");}
void secList(){if(!needAdmin())return;String j="{\"ssid\":\""+jsonEscape(wifiSsid)+"\",\"admins\":[";for(int i=0;i<adminCount;i++){if(i)j+=",";j+="{\"mac\":\""+adminMacs[i]+"\",\"name\":\""+jsonEscape(adminNames[i])+"\",\"surname\":\""+jsonEscape(adminSurnames[i])+"\"}";}j+="],\"white\":[";for(int i=0;i<whiteCount;i++){if(i)j+=",";j+="\""+whiteMacs[i]+"\"";}j+="],\"black\":[";for(int i=0;i<blackCount;i++){if(i)j+=",";j+="\""+blackMacs[i]+"\"";}j+="],\"employees\":[";for(int i=0;i<employeeCount;i++){if(i)j+=",";j+="\""+employeeMacs[i]+"\"";}j+="],\"whiteOn\":"+String(whiteFilterEnabled?"true":"false")+",\"blackOn\":"+String(blackFilterEnabled?"true":"false")+"}";webServer.send(200,"application/json",j);}bool secAllowed(String m){return isAdmin(m)||(!whiteFilterEnabled&&!blackFilterEnabled)||(whiteFilterEnabled&&hasMac(m,whiteMacs,whiteCount))||(blackFilterEnabled&&!hasMac(m,blackMacs,blackCount));}
void secEnforceConnected(){
  // فقط ایستگاه‌های غیرمجاز قطع شوند؛ نشست و اتصال مدیر حفظ می‌شود.
  if(!whiteFilterEnabled&&!blackFilterEnabled)return;
  wifi_sta_list_t st={};
  if(esp_wifi_ap_get_sta_list(&st)!=ESP_OK)return;
  for(int i=0;i<st.num;i++){
    String mac=macText(st.sta[i].mac);
    if(secAllowed(mac))continue;
    uint16_t aid=0;
    esp_err_t ge=esp_wifi_ap_get_sta_aid(st.sta[i].mac,&aid);
    if(ge==ESP_OK&&aid){
      esp_err_t de=esp_wifi_deauth_sta(aid);
      if(de!=ESP_OK)Serial.printf("[SECURITY] deauth failed: %d\n",(int)de);
      else secLog("STATION_REMOVED_BY_FILTER",mac);
    }else Serial.printf("[SECURITY] could not get AID: %d\n",(int)ge);
  }
}
void secMac(){if(!needAdmin())return;String m=normMac(webServer.arg("mac")),l=webServer.arg("list"),act=webServer.arg("action");if(!m.length()||(l!="white"&&l!="black"&&l!="employee")||isAdmin(m)){webServer.send(400,"application/json","{\"ok\":false,\"error\":\"invalid_device_or_list\"}");return;}String ow[24],ob[24],oe[24];for(int i=0;i<24;i++){ow[i]=whiteMacs[i];ob[i]=blackMacs[i];oe[i]=employeeMacs[i];}uint8_t wc=whiteCount,bc=blackCount,ec=employeeCount;String*arr=l=="white"?whiteMacs:(l=="black"?blackMacs:employeeMacs);uint8_t&n=l=="white"?whiteCount:(l=="black"?blackCount:employeeCount);bool wasEmployee=hasMac(m,employeeMacs,employeeCount);if(act=="remove")removeMac(m,arr,n);else if(act=="add"){if(!hasMac(m,arr,n)){if(n>=24){webServer.send(409,"application/json","{\"ok\":false,\"error\":\"list_full\"}");return;}arr[n++]=m;}if(l=="white")removeMac(m,blackMacs,blackCount);else if(l=="black")removeMac(m,whiteMacs,whiteCount);}else{webServer.send(400,"application/json","{\"ok\":false,\"error\":\"invalid_action\"}");return;}int deviceIx=-1;String oldRole;uint16_t oldPerm=0;if(l=="employee"&&wasEmployee!=(act=="add")){for(int i=0;i<knownDeviceCount;i++)if(knownDeviceMacs[i]==m){deviceIx=i;oldRole=knownDeviceRoles[i];oldPerm=knownDevicePerms[i];knownDeviceRoles[i]="کاربر عادی";knownDevicePerms[i]=SEC_PERM_DEFAULT;break;}}if(!saveSec()){for(int i=0;i<24;i++){whiteMacs[i]=ow[i];blackMacs[i]=ob[i];employeeMacs[i]=oe[i];}whiteCount=wc;blackCount=bc;employeeCount=ec;if(deviceIx>=0){knownDeviceRoles[deviceIx]=oldRole;knownDevicePerms[deviceIx]=oldPerm;}webServer.send(500,"application/json","{\"ok\":false,\"error\":\"storage_write_failed\"}");return;}webServer.send(200,"application/json","{\"ok\":true}");if(l!="employee"){delay(100);secEnforceConnected();}}
void secFilter(){if(!needAdmin())return;String m=webServer.arg("mode");bool on=webServer.arg("enabled")=="1";if(m=="white"){if(on&&!whiteCount){webServer.send(409,"application/json","{\"ok\":false,\"error\":\"empty_whitelist\"}");return;}whiteFilterEnabled=on;if(on)blackFilterEnabled=false;}else if(m=="black"){blackFilterEnabled=on;if(on)whiteFilterEnabled=false;}else{webServer.send(400,"application/json","{}");return;}if(!saveSec()){webServer.send(500,"application/json","{\"ok\":false}");return;}secEnforceConnected();webServer.send(200,"application/json","{\"ok\":true}");}
void secPublicReset(){if(!needAdmin())return;if(publicResetRequested||physicalConfirmKind){webServer.send(409,"application/json","{\"ok\":false}");return;}publicResetRequested=true;webServer.send(202,"application/json","{\"ok\":true,\"physical_confirmation_required\":true}");}
void secWifi(){if(!needAdmin())return;String n=webServer.arg("ssid"),p=webServer.arg("password");n.trim();if(!n.length()||n.length()>32||(p.length()&&(p.length()<8||p.length()>63))){webServer.send(400,"application/json","{\"ok\":false,\"error\":\"invalid_wifi\"}");return;}String nextPassword=p.length()?p:wifiPassword;if(!securityPrefs.begin("padhsec",false)){webServer.send(500,"application/json","{\"ok\":false,\"error\":\"storage_unavailable\"}");return;}size_t sw=securityPrefs.putString("ssid",n);size_t pw=securityPrefs.putString("wifipw",nextPassword);String savedSsid=securityPrefs.getString("ssid",""),savedPassword=securityPrefs.getString("wifipw","");securityPrefs.end();if(!sw||!pw||savedSsid!=n||savedPassword!=nextPassword){webServer.send(500,"application/json","{\"ok\":false,\"error\":\"storage_write_failed\"}");return;}wifiSsid=n;wifiPassword=nextPassword;wifiRestartPending=true;wifiRestartAt=millis()+6500;webServer.sendHeader("Cache-Control","no-store");webServer.send(202,"application/json","{\"ok\":true,\"reconnect_required\":true,\"restart_delay_ms\":6500}");}
uint8_t knownDeviceIndex(String m){for(int i=0;i<knownDeviceCount;i++)if(knownDeviceMacs[i]==m)return i;return 255;}
bool secMacConnected(String m,const wifi_sta_list_t& st){for(int i=0;i<st.num;i++)if(macText(st.sta[i].mac)==m)return true;return false;}
void secStations(){wifi_sta_list_t st={};wifi_sta_mac_ip_list_t ips={};if(esp_wifi_ap_get_sta_list(&st)!=ESP_OK){webServer.send(503,"application/json","{\"ok\":false}");return;}esp_wifi_ap_get_sta_list_with_ip(&st,&ips);String clientIp=webServer.client().remoteIP().toString(),clientMac=secClientMac();bool fullAccess=adminOK();String j="{\"ok\":true,\"ssid\":\""+jsonEscape(wifiSsid)+"\",\"adminCount\":"+String(fullAccess?adminCount:0)+",\"hasAdmin\":"+String(adminCount?"true":"false")+",\"thisClientIp\":\""+(fullAccess?clientIp:String(""))+"\",\"stations\":[";bool first=true;for(int i=0;i<st.num;i++){String m=macText(st.sta[i].mac);if(!fullAccess&&(!clientMac.length()||m!=clientMac))continue;uint8_t k=knownDeviceIndex(m);int ai=-1;for(int z=0;z<adminCount;z++)if(adminMacs[z]==m){ai=z;break;}String ip=(fullAccess&&i<ips.num)?IPAddress(ips.sta[i].ip.addr).toString():"";if(!first)j+=",";first=false;j+="{\"mac\":\""+m+"\",\"ip\":\""+ip+"\",\"rssi\":"+String(st.sta[i].rssi)+",\"admin\":"+String(ai>=0?"true":"false")+",\"adminName\":\""+(fullAccess&&ai>=0?jsonEscape(adminNames[ai]):"")+"\",\"adminSurname\":\""+(fullAccess&&ai>=0?jsonEscape(adminSurnames[ai]):"")+"\",\"name\":\""+(fullAccess&&k<24?jsonEscape(knownDeviceNames[k]):"")+"\",\"type\":\""+(fullAccess&&k<24?jsonEscape(knownDeviceTypes[k]):"")+"\",\"known\":"+String(k<24?"true":"false")+",\"white\":"+String(hasMac(m,whiteMacs,whiteCount)?"true":"false")+",\"black\":"+String(hasMac(m,blackMacs,blackCount)?"true":"false")+",\"employee\":"+String(hasMac(m,employeeMacs,employeeCount)?"true":"false")+"}";}j+="],\"saved\":[";first=true;for(int i=0;i<knownDeviceCount;i++){String m=knownDeviceMacs[i];if(!fullAccess&&(!clientMac.length()||m!=clientMac))continue;if(!first)j+=",";first=false;j+="{\"mac\":\""+m+"\",\"name\":\""+(fullAccess?jsonEscape(knownDeviceNames[i]):String(""))+"\",\"type\":\""+(fullAccess?jsonEscape(knownDeviceTypes[i]):String(""))+"\",\"connected\":"+String(secMacConnected(m,st)?"true":"false")+",\"admin\":"+String(isAdmin(m)?"true":"false")+",\"role\":\""+jsonEscape(knownDeviceRoles[i])+"\",\"permissions\":"+String(fullAccess?knownDevicePerms[i]:0)+",\"white\":"+String(hasMac(m,whiteMacs,whiteCount)?"true":"false")+",\"black\":"+String(hasMac(m,blackMacs,blackCount)?"true":"false")+",\"employee\":"+String(hasMac(m,employeeMacs,employeeCount)?"true":"false")+"}";}j+="]}";webServer.send(200,"application/json",j);}
void secDevice(){if(!needAdmin())return;String m=normMac(webServer.arg("mac")),a=webServer.arg("action");if(!m.length()){webServer.send(400,"application/json","{\"ok\":false}");return;}int idx=(int)knownDeviceIndex(m);if(a=="delete"){if(idx<0||idx>=knownDeviceCount){webServer.send(404,"application/json","{\"ok\":false}");return;}for(int i=idx;i<knownDeviceCount-1;i++){knownDeviceMacs[i]=knownDeviceMacs[i+1];knownDeviceNames[i]=knownDeviceNames[i+1];knownDeviceTypes[i]=knownDeviceTypes[i+1];knownDeviceRoles[i]=knownDeviceRoles[i+1];knownDevicePerms[i]=knownDevicePerms[i+1];}knownDeviceCount--;knownDeviceMacs[knownDeviceCount]=knownDeviceNames[knownDeviceCount]=knownDeviceTypes[knownDeviceCount]=knownDeviceRoles[knownDeviceCount]="";knownDevicePerms[knownDeviceCount]=0;}else if(a=="save"){if(idx==255){wifi_sta_list_t st={};if(esp_wifi_ap_get_sta_list(&st)!=ESP_OK||!secMacConnected(m,st)){webServer.send(409,"application/json","{\"ok\":false,\"error\":\"device_not_connected\"}");return;}}String n=webServer.arg("name"),t=webServer.arg("type");n.trim();if(!n.length()||n.length()>32){webServer.send(400,"application/json","{\"ok\":false,\"error\":\"invalid_name\"}");return;}if(t!="phone"&&t!="laptop"&&t!="tablet"&&t!="other")t="other";if(idx==255){if(knownDeviceCount>=24){webServer.send(507,"application/json","{\"ok\":false}");return;}idx=knownDeviceCount++;knownDeviceMacs[idx]=m;}knownDeviceNames[idx]=n;knownDeviceTypes[idx]=t;}else{webServer.send(400,"application/json","{\"ok\":false}");return;}if(!saveSec()){webServer.send(500,"application/json","{\"ok\":false}");return;}webServer.send(200,"application/json","{\"ok\":true}");}
void secPermissions(){if(!needAdmin())return;String m=normMac(webServer.arg("mac"));int ix=(int)knownDeviceIndex(m);if(ix<0||ix>=knownDeviceCount){webServer.send(404,"application/json","{\"ok\":false,\"error\":\"device_not_found\"}");return;}if(!hasMac(m,employeeMacs,employeeCount)){webServer.send(403,"application/json","{\"ok\":false,\"error\":\"device_not_employee\"}");return;}if(webServer.method()==HTTP_GET){webServer.send(200,"application/json","{\"ok\":true,\"role\":\""+jsonEscape(knownDeviceRoles[ix])+"\",\"permissions\":"+String(knownDevicePerms[ix])+"}");return;}String role=webServer.arg("role");role.trim();long mask=webServer.arg("permissions").toInt();if(!role.length()||role.length()>32||mask<0||mask>SEC_PERM_ALL){webServer.send(400,"application/json","{\"ok\":false,\"error\":\"invalid_role_or_permissions\"}");return;}knownDeviceRoles[ix]=role;knownDevicePerms[ix]=(uint16_t)mask;if(!saveSec()){webServer.send(500,"application/json","{\"ok\":false,\"error\":\"save_failed\"}");return;}secLog("PERMISSIONS_UPDATED",m+" "+role+" "+String(mask));webServer.send(200,"application/json","{\"ok\":true}");}
void secEvent(WiFiEvent_t e,WiFiEventInfo_t i){if(e==ARDUINO_EVENT_WIFI_AP_STACONNECTED&&apStationQueue){PendingApStation p={};memcpy(p.mac,i.wifi_ap_staconnected.mac,6);p.aid=i.wifi_ap_staconnected.aid;xQueueSend(apStationQueue,&p,0);}}
void secProcess(){if(!apStationQueue)return;PendingApStation p;while(xQueueReceive(apStationQueue,&p,0)==pdTRUE){String m=macText(p.mac);if(!secAllowed(m)){esp_wifi_deauth_sta(p.aid);secLog("STATION_BLOCKED",m);}}}
void secWifiRestart(){if(!wifiRestartPending||(int32_t)(millis()-wifiRestartAt)<0)return;wifiRestartPending=false;WiFi.softAPdisconnect(true);vTaskDelay(pdMS_TO_TICKS(250));bool ok=WiFi.softAP(wifiSsid.c_str(),wifiPassword.c_str(),6,false,4);Serial.printf("[WIFI] Restart %s SSID=%s\n",ok?"OK":"FAILED",wifiSsid.c_str());}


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
    Serial.println("[SD] ERROR: SD card unavailable; automatic reconnect enabled.");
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
// Three real peaking biquad filters (RBJ) on decoded PCM: bass 100 Hz,
 // mid 1 kHz, treble 8 kHz. Each band has an adjustable +/-12 dB range.
class PadhanisAudioOutputI2SEQ : public AudioOutputI2S {
  struct Biquad { float b0=1,b1=0,b2=0,a1=0,a2=0; };
  Biquad bands[3];
  float x1[3][2]={},x2[3][2]={},y1[3][2]={},y2[3][2]={};
  void normalizeBand(uint8_t index,float b0,float b1,float b2,float a0,float a1,float a2) {
    if(fabsf(a0)<0.000001f){bands[index].b0=1.0f;bands[index].b1=bands[index].b2=0.0f;bands[index].a1=bands[index].a2=0.0f;return;}
    bands[index].b0=b0/a0;bands[index].b1=b1/a0;bands[index].b2=b2/a0;
    bands[index].a1=a1/a0;bands[index].a2=a2/a0;
  }
  void designPeaking(uint8_t index,float frequency,float gainDb,float q) {
    const float sampleRate=44100.0f;
    const float A=powf(10.0f,gainDb/40.0f);
    const float w=2.0f*3.14159265358979323846f*frequency/sampleRate;
    const float cw=cosf(w),alpha=sinf(w)/(2.0f*q);
    normalizeBand(index,1.0f+alpha*A,-2.0f*cw,1.0f-alpha*A,
                  1.0f+alpha/A,-2.0f*cw,1.0f-alpha/A);
  }
  void designLowShelf(uint8_t index,float frequency,float gainDb) {
    const float sampleRate=44100.0f;
    const float A=powf(10.0f,gainDb/40.0f),w=2.0f*3.14159265358979323846f*frequency/sampleRate;
    const float cw=cosf(w),sw=sinf(w),alpha=sw*0.5f*1.41421356237f;
    const float beta=2.0f*sqrtf(A)*alpha;
    normalizeBand(index,A*((A+1.0f)-(A-1.0f)*cw+beta),
                  2.0f*A*((A-1.0f)-(A+1.0f)*cw),
                  A*((A+1.0f)-(A-1.0f)*cw-beta),
                  (A+1.0f)+(A-1.0f)*cw+beta,
                  -2.0f*((A-1.0f)+(A+1.0f)*cw),
                  (A+1.0f)+(A-1.0f)*cw-beta);
  }
  void designHighShelf(uint8_t index,float frequency,float gainDb) {
    const float sampleRate=44100.0f;
    const float A=powf(10.0f,gainDb/40.0f),w=2.0f*3.14159265358979323846f*frequency/sampleRate;
    const float cw=cosf(w),sw=sinf(w),alpha=sw*0.5f*1.41421356237f;
    const float beta=2.0f*sqrtf(A)*alpha;
    normalizeBand(index,A*((A+1.0f)+(A-1.0f)*cw+beta),
                  -2.0f*A*((A-1.0f)+(A+1.0f)*cw),
                  A*((A+1.0f)+(A-1.0f)*cw-beta),
                  (A+1.0f)-(A-1.0f)*cw+beta,
                  2.0f*((A-1.0f)-(A+1.0f)*cw),
                  (A+1.0f)-(A-1.0f)*cw-beta);
  }
public:
  float bass=0.0f,mid=0.0f,treble=0.0f;
  bool enabled=true;
  float playbackSpeed=1.0f,speedAccumulator=0.0f;
  void SetPlaybackSpeed(float factor) { playbackSpeed=constrain(factor,0.5f,2.0f);speedAccumulator=0.0f; }
  void SetEQ(float b,float m,float t,bool on=true) {
    bass=constrain(b,-12.0f,12.0f);mid=constrain(m,-12.0f,12.0f);treble=constrain(t,-12.0f,12.0f);enabled=on;
    // Bass and treble are shelves; midrange is a peaking band.
    designLowShelf(0,180.0f,bass);
    designPeaking(1,1000.0f,mid,0.85f);
    designHighShelf(2,6500.0f,treble);
    for(uint8_t k=0;k<3;k++)for(uint8_t c=0;c<2;c++)
      x1[k][c]=x2[k][c]=y1[k][c]=y2[k][c]=0.0f;
  }
  bool ConsumeSample(int16_t sample[2]) override {
    speedAccumulator+=1.0f/playbackSpeed;
    uint8_t outputFrames=(uint8_t)speedAccumulator;speedAccumulator-=outputFrames;
    if(outputFrames==0)return true;
    int16_t processed[2]={sample[0],sample[1]};
    if(enabled)for(uint8_t c=0;c<2;c++){
      float value=(float)processed[c];
      for(uint8_t k=0;k<3;k++){
        const Biquad& q=bands[k];
        float out=q.b0*value+q.b1*x1[k][c]+q.b2*x2[k][c]-q.a1*y1[k][c]-q.a2*y2[k][c];
        x2[k][c]=x1[k][c];x1[k][c]=value;y2[k][c]=y1[k][c];y1[k][c]=out;value=out;
      }
      if(value>32767.0f)value=32767.0f;if(value<-32768.0f)value=-32768.0f;
      processed[c]=(int16_t)value;
    }
    for(uint8_t n=0;n<outputFrames;n++){int16_t frame[2]={processed[0],processed[1]};if(!AudioOutputI2S::ConsumeSample(frame))return false;}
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
// User-tunable analog sensitivity (12-bit ADC; calibrated center is measured at boot).
const int JOY_DEADZONE_X = 520;
const int JOY_DEADZONE_Y = 520;
const uint32_t JOY_SAMPLE_INTERVAL_MS = 20;
static uint16_t joyNeutralStableMs = 100;
static uint16_t joyDebounceMs = 75;
static uint16_t joyRepeatMs = 110;
uint32_t joyLastActionMs=0, joyLastPressMs=0;
uint32_t joyNeutralSinceMs=0, joyCandidateSinceMs=0;
// Volume starts changing only after a deliberate 1-second hold.
uint32_t joyVolumeHoldSinceMs=0, joyVolumeRepeatMs=0;
const uint32_t JOY_VOLUME_HOLD_DELAY_MS = 1000;
// Repeat interval is configurable and applies only to held volume commands.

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
static void saveMasterVolume(float gain){Preferences p;if(!p.begin("padhvol",false))return;p.putUShort("master",(uint16_t)constrain((int)lroundf(gain*100.0f),0,200));p.end();}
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
#define RELAY_GROUPS_PATH "/relay_groups.cfg"
uint8_t relayGroupId[8]={0,0,0,0,0,0,0,0};
uint8_t expandRelayGroups(uint8_t mask){for(uint8_t g=1;g<=4;g++){uint8_t m=0;for(uint8_t i=0;i<8;i++)if(relayGroupId[i]==g)m|=(uint8_t)(1U<<i);if(mask&m)mask|=m;}return mask;}
TwoWire RelayWire(1);
String relayNames[8] = {"رله ۱","رله ۲","رله ۳","رله ۴","رله ۵","رله ۶","رله ۷","رله ۸"};
uint8_t lastRelayOutput = 0xFF;
bool relayOutputKnown = false;
SemaphoreHandle_t alarmMutex = nullptr;
TaskHandle_t relayTaskHandle = nullptr;

// فرمان‌های صوتی فقط در task هسته ۱ اجرا می‌شوند.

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

// پذیرش فرمت‌های صوتی هنگام بارگذاری از گوشی؛
// این تابع به‌تنهایی به معنی پشتیبانی decoder از همه فرمت‌ها نیست.
bool isSupportedAudioUpload(String name)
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
  return a.repeatCount>=1 && a.repeatCount<=20 && a.gain>=0.0f && a.gain<=3.8f;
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
  activeMask=expandRelayGroups(activeMask);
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

void loadRelayGroups(){for(uint8_t i=0;i<8;i++)relayGroupId[i]=0;if(!SD.exists(RELAY_GROUPS_PATH))return;File f=SD.open(RELAY_GROUPS_PATH,FILE_READ);if(!f)return;for(uint8_t i=0;i<8&&f.available();i++){String v=f.readStringUntil('\\n');v.trim();relayGroupId[i]=(uint8_t)constrain(v.toInt(),0,4);}f.close();}
bool saveRelayGroups(){const char* t="/relay_groups.tmp";const char* b="/relay_groups.bak";if(SD.exists(t))SD.remove(t);File f=SD.open(t,FILE_WRITE);if(!f)return false;for(uint8_t i=0;i<8;i++)f.println((int)relayGroupId[i]);f.flush();f.close();bool had=SD.exists(RELAY_GROUPS_PATH);if(SD.exists(b))SD.remove(b);if(had&&!SD.rename(RELAY_GROUPS_PATH,b)){SD.remove(t);return false;}if(!SD.rename(t,RELAY_GROUPS_PATH)){if(had)SD.rename(b,RELAY_GROUPS_PATH);SD.remove(t);return false;}if(had&&SD.exists(b))SD.remove(b);return true;}
void handleApiRelayGroups(){String j="[";for(uint8_t i=0;i<8;i++){if(i)j+=",";j+=String((int)relayGroupId[i]);}j+="]";webServer.sendHeader("Cache-Control","no-store");webServer.send(200,"application/json",j);}
void handleRelayGroupsPost(){uint8_t p[8];for(uint8_t i=0;i<8;i++){String k="relayGroup"+String(i);if(!webServer.hasArg(k.c_str())){webServer.send(400,"text/plain","Missing group");return;}int v=webServer.arg(k.c_str()).toInt();if(v<0||v>4){webServer.send(400,"text/plain","Group must be 0..4");return;}p[i]=(uint8_t)v;}uint8_t old[8];memcpy(old,relayGroupId,8);memcpy(relayGroupId,p,8);if(!saveRelayGroups()){memcpy(relayGroupId,old,8);webServer.send(500,"text/plain","Save failed");return;}manualRelayMask=expandRelayGroups((uint8_t)manualRelayMask);manualRelayOverrideMask=expandRelayGroups((uint8_t)manualRelayOverrideMask);Serial.println("[RELAY] Groups saved");webServer.send(200,"text/plain","OK");}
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
  if(alarmMutex && xSemaphoreTake(alarmMutex,0)!=pdTRUE)return;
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

  File rootDir = SD.open("/");
  if (!rootDir || !rootDir.isDirectory()) {
    if (rootDir) rootDir.close();
    Serial.println("[PLAYLIST] ROOT OPEN FAILED");
    cachedCurrentFolderListJson = "[]";
    return;
  }
  // فهرست پخش فیزیکی از تمام پوشه‌های کارت حافظه ساخته می‌شود.
  auto collectTracks = [&](auto&& self, File& folder, const String& folderPath, uint8_t depth) -> void {
    if (depth > 8) return;
    while (true) {
      File entry = folder.openNextFile();
      if (!entry) break;
      String name = getFileName(entry.name());
      String childPath = (folderPath == "/") ? "/" + name : folderPath + "/" + name;
      if (entry.isDirectory()) {
        entry.close();
        File subDir = SD.open(childPath);
        if (subDir && subDir.isDirectory()) self(self, subDir, childPath, depth + 1);
        if (subDir) subDir.close();
      } else {
        if (isMP3(name) && playlistCount < MAX_PLAYLIST) playlist[playlistCount++] = childPath;
        entry.close();
      }
    }
  };
  collectTracks(collectTracks, rootDir, "/", 0);
  rootDir.close();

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
#home h2{color:var(--th-home-text,#5d4d2e);background:var(--th-home-bar,#eee9dc);padding:7px 10px;border-radius:9px}
#player h2{color:var(--th-player-text,#5d4d2e);background:var(--th-player-bar,#eee9dc);padding:7px 10px;border-radius:9px}
#alarms h2{color:var(--th-alarms-text,#5d4d2e);background:var(--th-alarms-bar,#eee9dc);padding:7px 10px;border-radius:9px}
#files h2{color:var(--th-files-text,#5d4d2e);background:var(--th-files-bar,#eee9dc);padding:7px 10px;border-radius:9px}
#today h2{color:var(--th-today-text,#5d4d2e);background:var(--th-today-bar,#eee9dc);padding:7px 10px;border-radius:9px}
#settings h2{color:var(--th-settings-text,#5d4d2e);background:var(--th-settings-bar,#eee9dc);padding:7px 10px;border-radius:9px}
#home #relaySectionHead{color:var(--th-relays-text,#5d4d2e);background:var(--th-relays-bar,#eee9dc);padding:7px 10px;border-radius:9px}
#home .quick-relay-grid button{color:var(--th-relays-text,#5d4d2e);border-color:var(--th-relays-bar,#eee9dc)}
#home .quick-relay-grid button.on{background:var(--th-relays-bar,#eee9dc);border-color:var(--th-relays-text,#5d4d2e)}
*{box-sizing:border-box}html,body{margin:0;min-height:100%;scroll-behavior:smooth}body{font:15px/1.65 Tahoma,"Segoe UI",system-ui,sans-serif;color:var(--text);background:var(--bg-img),radial-gradient(900px 500px at 85% -10%,rgba(34,211,238,.20),transparent),radial-gradient(700px 500px at 0 100%,rgba(217,70,239,.15),transparent),linear-gradient(160deg,#050b1f,#0a1a3f);background-size:cover;background-position:center;background-attachment:fixed;background-repeat:no-repeat;background-color:#050b1f}
:focus-visible{outline:2px solid var(--cyan);outline-offset:3px}button:active:not(:disabled){transform:translateY(1px)}button:focus-visible,a:focus-visible,input:focus-visible,select:focus-visible{outline-offset:3px}button,input,select{font:inherit}button{color:var(--text);background:rgba(255,255,255,.07);border:1px solid var(--border);border-radius:13px;padding:9px 13px;min-height:42px;cursor:pointer;transition:border-color .15s,background .15s}button:hover:not(:disabled){border-color:var(--cyan)}button:disabled{opacity:.45;cursor:not-allowed}a{color:inherit}.app{display:grid;min-height:100vh}.nav{position:fixed;bottom:0;inset-inline:0;z-index:5;background:rgba(5,11,31,.95);backdrop-filter:blur(14px);border-top:1px solid var(--border);padding:8px 5px calc(8px + env(safe-area-inset-bottom))}.brand{display:none}#tabs{display:flex;gap:3px}#tabs a{flex:1;display:flex;flex-direction:column;align-items:center;justify-content:center;gap:2px;padding:7px 2px;min-height:58px;color:var(--muted);text-decoration:none;font-size:10.5px;text-align:center;line-height:1.3;border-radius:12px}#tabs a i{font-style:normal;font-size:20px;display:grid;place-items:center}#tabs a i svg{width:21px;height:21px;fill:none;stroke:currentColor;stroke-width:1.8;stroke-linecap:round;stroke-linejoin:round}#tabs a.on{color:var(--cyan);background:rgba(34,211,238,.10)}.navfoot{display:none}main{width:100%;max-width:1000px;margin:auto;padding:18px 14px 100px}.top{display:flex;align-items:center;justify-content:space-between;gap:12px;margin:2px 0 18px}.top h1{margin:0;font-size:clamp(20px,4vw,28px);letter-spacing:-.3px}.top p{margin:3px 0 0;color:var(--muted);font-size:13px}.pill{display:inline-flex;align-items:center;gap:6px;padding:4px 11px;border-radius:99px;font-size:12px;background:rgba(255,255,255,.08);color:var(--muted);white-space:nowrap}.pill:before{content:"";width:7px;height:7px;border-radius:50%;background:currentColor}.pill.ok{background:rgba(52,211,153,.14);color:var(--ok)}.pill.bad{background:rgba(255,107,129,.14);color:var(--bad)}.pg{display:none}.pg.on{display:block;animation:appear .18s ease-out}@keyframes appear{from{opacity:.65;transform:translateY(3px)}to{opacity:1;transform:none}}.card{background:var(--panel);border:1px solid var(--border);border-radius:20px;padding:18px;margin-bottom:14px;backdrop-filter:blur(12px);box-shadow:var(--shadow);min-width:0}.card h2,.card h3{margin:0 0 12px;font-size:16px}.muted,.note{color:var(--muted)}.note{font-size:12.5px;margin:8px 0}.small{font-size:12px}.split{display:grid;grid-template-columns:1fr;gap:14px}.player{text-align:center}.eyebrow{font-size:11px;color:var(--cyan);letter-spacing:1px}.art{width:112px;height:112px;margin:10px auto 12px;border-radius:50%;display:grid;place-items:center;overflow:hidden;font-size:40px;background:radial-gradient(circle at 30% 25%,#1e3a5f,#081226 72%);color:var(--cyan);box-shadow:0 0 28px rgba(34,211,238,.12);border:1px solid var(--border)}.art img{width:100%;height:100%;object-fit:cover}.art.no-cover .cover-fallback{display:block}.cover-fallback{display:none}.ctl svg{width:23px;height:23px;fill:currentColor;stroke:currentColor;stroke-width:1.5;stroke-linejoin:round}.ctl .main svg{width:28px;height:28px}.section-enable{appearance:none;width:17px;height:17px;vertical-align:-3px;border:1px solid var(--cyan);border-radius:5px;background:#071127;margin-inline-end:6px}.section-enable:checked{background:var(--cyan);box-shadow:inset 0 0 0 4px #071127}.section-disabled{opacity:.42;pointer-events:none}.play-file{width:40px;height:40px;min-width:40px!important;padding:7px!important;border-radius:50%;color:var(--cyan);display:grid;place-items:center}.play-file svg{width:20px;height:20px;fill:currentColor}.file-menu{position:relative;flex:none}.file-menu summary{list-style:none;cursor:pointer;width:36px;height:36px;border-radius:50%;display:grid;place-items:center;background:rgba(255,255,255,.07);font-size:20px}.file-menu summary::-webkit-details-marker{display:none}.file-menu[open] .file-actions{display:grid}.file-actions{display:none;position:absolute;z-index:8;inset-inline-end:0;top:39px;min-width:145px;padding:6px;background:#101d3c;border:1px solid var(--border);border-radius:13px;box-shadow:var(--shadow);gap:4px}.file-actions button{width:100%;text-align:right;min-height:36px;border:0;background:transparent;font-size:12px}.trk{font-size:18px;font-weight:700;word-break:break-word;direction:auto;min-height:30px}.state{font-size:12px;color:var(--muted);margin-top:3px}.ctl{direction:ltr;display:flex;justify-content:center;align-items:center;gap:9px;margin:17px 0 8px}.ctl button{width:48px;height:48px;border-radius:50%;padding:0;font-size:20px}.ctl .main{width:62px;height:62px;background:linear-gradient(135deg,var(--cyan),#3b82f6);color:#04101f;border:0;font-size:24px}.modes{display:flex;flex-wrap:wrap;gap:7px;justify-content:center;margin:12px 0}.modes button{font-size:12px;padding:7px 10px;min-height:36px}.modes button.on,.primary{background:linear-gradient(135deg,#0891b2,#7c3aed);border-color:transparent}.volhead{display:flex;align-items:center;justify-content:space-between;gap:10px;margin-top:15px;font-size:13px}.volhead strong{color:var(--cyan);direction:ltr}input[type=range]{direction:ltr;width:100%;accent-color:var(--cyan);height:30px;margin:3px 0}.home-seek-row{display:flex;direction:ltr;align-items:center;gap:10px}.home-seek-row input{flex:1;min-width:0}.speed-chip{min-width:58px;font-weight:800;color:var(--cyan);border-color:var(--cyan);direction:ltr}.quick-relay-head{margin-top:16px;margin-bottom:9px;text-align:right;font-size:13px;font-weight:700}.quick-relay-grid{display:grid;grid-template-columns:repeat(4,minmax(0,1fr));gap:7px}.quick-relay-grid button{min-width:0;padding:8px 4px;font-size:12px;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}.quick-relay-grid button.on{background:rgba(16,185,129,.2);border-color:var(--ok);color:var(--ok)}.hint{font-size:11px;color:var(--muted);text-align:right}.sys{display:grid;grid-template-columns:auto minmax(0,1fr);gap:9px 14px;margin:0;font-size:13px}.sys dt{color:var(--muted)}.sys dd{margin:0;word-break:break-word;text-align:left;direction:auto}.banner{padding:13px;border-radius:14px;margin-bottom:14px;border:1px solid var(--magenta);background:rgba(217,70,239,.09);font-size:13px}.banner code,.note code{direction:ltr;unicode-bidi:isolate;font-size:12px}.sectionhead{display:flex;align-items:center;justify-content:space-between;gap:12px;margin-bottom:12px}.sectionhead h2{margin:0}.crumbs{display:flex;flex-wrap:wrap;align-items:center;gap:6px;margin:10px 0}.crumbs button{font-size:12px;min-height:34px;padding:5px 10px}.list{display:grid;gap:7px}.item{display:flex;align-items:center;gap:8px;padding:10px;border-radius:14px;background:rgba(255,255,255,.045);border:1px solid rgba(90,140,255,.1);min-width:0}.item .nm{flex:1;min-width:0;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}.item small{display:block;color:var(--muted);white-space:normal;font-size:11px}.item button{min-width:40px;padding:5px 10px;min-height:38px}.item select{min-width:145px;max-width:58%;padding:7px 9px;border-radius:10px;background:#101d3c;color:var(--text);border:1px solid var(--border)}.danger{color:var(--bad)}.empty{padding:18px;text-align:center;border:1px dashed var(--border);border-radius:15px;color:var(--muted);font-size:13px}.formrow{display:grid;grid-template-columns:1fr;gap:10px}.field label{display:block;color:var(--muted);font-size:12px;margin-bottom:4px}.field input,.field select{width:100%;padding:10px 12px;margin:0;color:var(--text);background:rgba(2,8,28,.65);border:1px solid var(--border);border-radius:12px;min-height:44px}.field input[type=file]{padding:8px}.uploadbtn{width:100%;margin-top:9px;background:linear-gradient(135deg,#0891b2,#7c3aed);border:0}.progress{width:100%;height:10px;margin:10px 0;accent-color:var(--cyan)}.todo{display:flex;flex-wrap:wrap;gap:8px}.todo span{padding:5px 10px;border:1px dashed var(--magenta);border-radius:99px;font-size:12px;color:#f0abfc}.settingrow{display:flex;align-items:flex-start;justify-content:space-between;gap:12px;padding:12px 0;border-bottom:1px solid rgba(90,140,255,.12)}.settingrow:last-child{border-bottom:0}.settingrow span:first-child{color:var(--muted)}#toasts{position:fixed;top:10px;inset-inline:10px;z-index:9;display:grid;gap:6px;pointer-events:none}.toast{background:rgba(11,27,61,.96);border:1px solid var(--bad);border-radius:999px;padding:6px 12px;width:max-content;max-width:min(92vw,420px);margin:auto;box-shadow:0 6px 20px rgba(0,0,0,.25);font-size:11px;line-height:1.4;color:#ffe4e8}.toast.bad{border-color:var(--bad)}
input[type=range].volume-range{appearance:none;height:8px;border-radius:99px;background:linear-gradient(90deg,#22d3ee 0%,#22d3ee 83.333%,#f59e0b 83.333%,#f59e0b 91.667%,#ef4444 91.667%,#ef4444 100%);outline:none}input[type=range].volume-range::-webkit-slider-thumb{appearance:none;width:19px;height:19px;border-radius:50%;background:#f8fafc;border:3px solid #0891b2;box-shadow:0 1px 5px #0008}input[type=range].volume-range::-moz-range-thumb{width:15px;height:15px;border-radius:50%;background:#f8fafc;border:3px solid #0891b2}
.field input[type=checkbox],.modes input[type=checkbox]{appearance:none;width:19px;height:19px;min-height:19px;vertical-align:middle;border:1px solid rgba(125,160,220,.65);border-radius:6px;background:rgba(2,8,28,.7);display:inline-grid;place-content:center;cursor:pointer}.field input[type=checkbox]::before,.modes input[type=checkbox]::before{content:"";width:9px;height:5px;border:2px solid #04101f;border-top:0;border-right:0;transform:rotate(-45deg) scale(0);transition:transform .12s}.field input[type=checkbox]:checked,.modes input[type=checkbox]:checked{background:var(--cyan);border-color:var(--cyan)}.field input[type=checkbox]:checked::before,.modes input[type=checkbox]:checked::before{transform:rotate(-45deg) scale(1)}
.focus-alarm{outline:2px solid var(--cyan);background:rgba(34,211,238,.12)!important}.alarm-menu{position:relative;flex:none}.alarm-menu summary{list-style:none;cursor:pointer;width:34px;height:34px;border-radius:50%;display:grid;place-items:center;background:rgba(255,255,255,.07);font-size:20px}.alarm-menu summary::-webkit-details-marker{display:none}.alarm-menu[open] .alarm-actions{display:grid}.alarm-actions{display:none;position:absolute;z-index:4;inset-inline-end:0;top:38px;min-width:145px;padding:6px;background:#101d3c;border:1px solid var(--border);border-radius:13px;box-shadow:var(--shadow);gap:4px}.alarm-actions button{width:100%;text-align:right;min-height:36px;border:0;background:transparent;font-size:12px}.footnote{text-align:center;color:var(--muted);font-size:11px;margin:22px 0 0}
@media(min-width:760px){.app{grid-template-columns:240px minmax(0,1fr)}.nav{position:sticky;top:0;height:100vh;border:0;border-inline-end:1px solid var(--border);padding:24px 13px;display:flex;flex-direction:column}.brand{display:block;font-size:18px;font-weight:bold;margin-bottom:22px;padding:0 8px}.brand b{color:var(--cyan)}#tabs{flex-direction:column;gap:4px}#tabs a{flex-direction:row;justify-content:flex-start;gap:11px;font-size:14px;padding:12px;text-align:right}#tabs a i{width:28px;text-align:center}.navfoot{display:block;margin-top:auto;padding:12px 8px;border-top:1px solid var(--border)}main{padding:30px 28px 40px}.split{grid-template-columns:minmax(0,1.25fr) minmax(0,.85fr)}.formrow{grid-template-columns:1fr 1fr}.formrow .full{grid-column:1/-1}}
@media(min-width:1120px){main{padding-inline:40px}}
@media(prefers-reduced-motion:reduce){*,*::before,*::after{scroll-behavior:auto!important;animation:none!important;transition:none!important}}

/* MIUI-inspired local interface: soft neutral surfaces, rounded cards, restrained champagne-gold accent. */
:root{--bg-img:none;--panel:#ffffff;--border:#e7e5df;--cyan:#b79d62;--magenta:#b79d62;--text:#242424;--muted:#77756f;--bad:#c64f54;--ok:#64866d;--shadow:0 5px 18px rgba(30,28,22,.07)}
html,body{background:#f3f3f1!important;color:#242424}
body{background-image:none!important;background-color:#f3f3f1!important}
.nav{background:rgba(255,255,255,.97);border-top:1px solid #e8e6e0;backdrop-filter:blur(16px)}
#tabs a{color:#77756f}#tabs a.on{color:#9e854e;background:#f4f0e5}
.card{background:#fff;border:1px solid #e9e7e1;border-radius:18px;box-shadow:0 5px 18px rgba(30,28,22,.06);backdrop-filter:none}
button{color:#34332f;background:#f7f7f5;border:1px solid #e4e2dc;border-radius:13px}
button:hover:not(:disabled){border-color:#b79d62}
.primary,.modes button.on,.uploadbtn{background:#b79d62!important;color:#fff!important;border-color:#b79d62!important}
.ctl .main{background:#b79d62;color:#fff;border:0}
.eyebrow,.volhead strong,.speed-chip{color:#a68d58}
.speed-chip{border-color:#d6c9a8}
input[type=range]{accent-color:#b79d62}
.field input,.field select,.item select{background:#fafaf8;color:#292824;border:1px solid #e5e3dd}
.item{background:#fafaf8;border:1px solid #eeece7}
.file-actions{background:#fff;border-color:#e6e3dc}
.file-actions button{background:transparent}
.quick-relay-grid button.on{background:#e8e0cd!important;border-color:#b79d62!important;color:#715e36!important}
#home #relaySectionHead{background:#eee9dc;color:#5d4d2e}
#home .quick-relay-grid button{color:#4b473d;border-color:#ded6c4}
#home #relaySectionHead{background:transparent!important;color:#4b473d!important;padding:7px 0!important}
#home .quick-relay-grid button{background:#89816f!important;color:#fff!important;border:1px solid #756d5c!important;font-weight:700;text-shadow:0 1px 1px rgba(0,0,0,.2)}
#home .quick-relay-grid button.on{background:#b79d62!important;border-color:#8f7847!important;color:#fff!important}
#home .quick-relay-grid button:disabled{opacity:.8}
.banner{border-color:#d8caa7;background:#f7f3e9;color:#5d523d}
.pill{background:#f1f0ec;color:#77756f}.pill.ok{background:#eaf1eb;color:#54765d}.pill.bad{background:#f8eaea;color:#ad4d53}
.art{background:radial-gradient(circle at 30% 25%,#55534e,#171717 72%);color:#c6ae76;border:1px solid #444;box-shadow:0 0 24px rgba(0,0,0,.13)}
.player{background:#202020;color:#f5f4f0;border-color:#2b2b2b}
.player .state,.player .note,.player .hint,.player .volhead label{color:#c4c1b9}
.player .trk{color:#fff}.player .eyebrow{color:#c6ae76}.player button{background:#30302e;color:#f4f2ec;border-color:#45443f}.player .ctl .main{background:#b79d62;color:#fff}.player input[type=range]{accent-color:#b79d62}.player .quick-relay-head{color:#e8dfcb}
.top-title-line{display:flex;align-items:center;gap:12px;min-width:0}.top-left{min-width:0}.header-clock{display:inline-flex;align-items:center;justify-content:center;width:42px;height:42px;min-width:42px;box-sizing:border-box;padding:0;border-radius:50%;background:#eee9dc;color:#715e36;font-size:14px;font-weight:700;direction:ltr;font-variant-numeric:tabular-nums;letter-spacing:0}.top p{color:#77756f}
.color-sample-canvas[hidden]{display:none}.color-sample-canvas{display:block;width:100%;max-height:270px;object-fit:contain;margin:12px 0;border-radius:13px;background:repeating-conic-gradient(#ddd 0% 25%,#fff 0% 50%) 50%/16px 16px;touch-action:pan-y;border:1px solid #e5e3dd;cursor:crosshair}
.device-color-preview{display:flex;align-items:center;gap:10px;margin:12px 0;padding:10px;border:1px solid #e8e5dd;border-radius:12px;background:#faf9f6;flex-wrap:wrap}.device-color-swatch{width:32px;height:32px;border-radius:9px;border:1px solid rgba(0,0,0,.16);background:#008B8B}.device-color-preview #deviceColorHex{font-family:monospace;font-weight:700;direction:ltr}.device-color-preview #deviceColorTargetLabel{color:#77756f;font-size:12px}
.upload-card{border:1px solid #d8caa7;background:#fffdf8}.upload-card h2{color:#715e36}
@media(min-width:700px){.top-title-line{gap:16px}.header-clock{font-size:16px;min-width:82px}}

/* Cream dropdown surfaces with dark readable text, including native option menus. */
select, .field select, .item select { color:#302b22 !important; background:#f3eddf !important; border:1px solid #d8cbb0 !important; color-scheme:light; }
select option, select optgroup { color:#302b22 !important; background:#f3eddf !important; }
/* White button labels on warm dark surfaces for clear contrast. */
button:not(.ctl .main) { color:#fff !important; background:#887b61; border-color:#76694f; text-shadow:0 1px 1px rgba(0,0,0,.16); }
button:hover:not(:disabled) { background:#76694f; }
.primary, .modes button.on, .uploadbtn { color:#fff !important; background:#a88f5c !important; border-color:#947b4c !important; }
.ctl .main { color:#fff !important; }
#home .quick-relay-grid button, #home .quick-relay-grid button.on { color:#fff !important; }
.file-actions button, .alarm-actions button { color:#fff !important; background:#887b61 !important; }

/* Readable native selection controls and high-contrast action buttons. */
button,.quick-relay-grid button,.quick-relay-grid button.on{color:#fff}
select,select option,select optgroup{background-color:#f4efdf!important;color:#252525!important}
select{border-color:#c9bea4!important;color-scheme:light}
.lock-setting-label{display:flex;align-items:flex-start;gap:10px;line-height:1.9;cursor:pointer}.lock-setting-label input{flex:0 0 auto;margin-top:7px}.settings-locked .card:not(#settingsLockCard){opacity:.58}.settings-locked #settingsLockCard{border:1px solid var(--accent,#319b65)}
.admin-row{background:#f7f7f5!important;color:#34332f!important;border:1px solid #e6e4de!important}.admin-row .small{color:#66645e!important}.security-list-member{background:#f7f7f5!important;color:#34332f!important;border:1px solid #e6e4de!important}.security-list-member .small{color:#66645e!important}.header-transport{width:38px;height:38px;min-width:38px;max-width:38px;flex:0 0 38px;aspect-ratio:1/1;box-sizing:border-box;padding:0;border-radius:50%!important;font-weight:800;line-height:1;display:inline-flex;align-items:center;justify-content:center;border:1px solid #e4e2dc;background:#fff;color:#34332f}.top-title-line{display:flex;align-items:center;gap:10px}.security-filter-row{display:flex;flex-wrap:wrap;gap:14px;margin:12px 0}.security-filter-row label{display:flex;align-items:center;gap:8px}.security-filter-row input{margin:0}.admin-row{background:#f7f7f5!important;color:#34332f!important;border:1px solid #e6e4de!important;border-radius:12px;padding:10px}.admin-row .small{color:#66645e!important}.file-menu{position:relative;display:inline-block}.file-menu summary{cursor:pointer;list-style:none;width:36px;height:36px;display:grid;place-items:center;padding:0;border-radius:50%;background:#fff!important;color:#34332f!important;border:1px solid #e5e3dd!important;font-size:20px;line-height:1}.file-menu summary::-webkit-details-marker{display:none}.file-actions{position:absolute;z-index:20;inset-inline-end:0;top:calc(100% + 5px);min-width:180px;padding:8px;background:#fff!important;color:#34332f!important;border:1px solid #e5e3dd!important;border-radius:12px;box-shadow:0 8px 24px rgba(20,20,20,.14);gap:4px}.file-actions button{display:block;width:100%;margin:3px 0;text-align:right;background:#f7f7f5!important;color:#34332f!important;border:1px solid #eceae5!important;border-radius:9px}
.toast.good{border-color:#319b65;background:#173d2b;color:#e9fff1}.toast.bad{border-color:#cf4545}.admin-row{background:#f4efdf!important;color:#514633!important;border:1px solid #d9cfb8!important}.admin-row .small{color:#766b59!important}#tabs{direction:rtl}#tabs a{direction:rtl}#tabs a i{height:24px;min-height:24px;line-height:24px;display:grid;place-items:center;align-self:center;margin:0;transform:none}#tabs a i svg{display:block;width:21px;height:21px}#tabs a span{display:block;line-height:1.25}
.password-field{display:flex;align-items:stretch;gap:6px;width:100%}.password-field>input{flex:1;min-width:0}.password-visibility{flex:0 0 42px;min-width:42px;padding:0;border-radius:10px;background:#f7f7f5!important;color:#34332f!important;font-size:19px;line-height:1}.sec-wizard{width:min(92vw,440px);border:1px solid #d8cbb0;border-radius:18px;padding:22px;background:#fff;color:#302b22;box-shadow:0 18px 60px #0005}.sec-wizard::backdrop{background:#0008;backdrop-filter:blur(3px)}.sec-wizard h2{margin:0 0 12px;color:#514633}.sec-wizard .field{margin:12px 0}.sec-wizard input{width:100%;box-sizing:border-box}.sec-wizard form>button:last-child{margin-top:12px}.sec-wizard [hidden]{display:none!important}

/* Final menu and alarm-relay palette corrections. */
.file-actions,
.alarm-actions {
  background:#fff !important;
  color:#302b22 !important;
  border:1px solid #e6ddca !important;
}
.file-actions button,
.file-actions button:not(.danger),
.alarm-actions button {
  color:#302b22 !important;
  background:#f3eddf !important;
  border:1px solid #e3d7bd !important;
  text-shadow:none !important;
}
.file-actions button:hover:not(:disabled),
.alarm-actions button:hover:not(:disabled) {
  color:#211d16 !important;
  background:#e9dfca !important;
}
#alarms #alarmform .modes label {
  display:inline-flex;
  align-items:center;
  gap:7px;
  padding:7px 10px;
  border-radius:9px;
  background:#f3eddf;
  color:#302b22;
  border:1px solid #e3d7bd;
}
#alarms #alarmform .modes input[type="checkbox"] {
  background:#f3eddf !important;
  border:1px solid #c9b991 !important;
}
#alarms #alarmform .modes input[type="checkbox"]:checked {
  background:#319b65 !important;
  border-color:#278653 !important;
}
#alarms #alarmform .modes input[type="checkbox"]:checked::before {
  border-color:#fff !important;
}
.header-clock {
  width:48px !important;
  height:48px !important;
  min-width:48px !important;
  max-width:48px !important;
  flex:0 0 48px !important;
  font-size:15px !important;
}
#globalPlayPause.header-transport {
  display:inline-flex !important;
  align-items:center !important;
  justify-content:center !important;
  box-sizing:border-box !important;
  width:48px !important;
  height:48px !important;
  min-width:48px !important;
  max-width:48px !important;
  min-height:48px !important;
  max-height:48px !important;
  flex:0 0 48px !important;
  aspect-ratio:1 / 1 !important;
  padding:0 !important;
  border-radius:50% !important;
  line-height:1 !important;
}


/* Explicit readable colors for every file, folder, program and alarm overflow menu. */
.file-actions,
.alarm-actions {
  background:#fff !important;
  color:#302b22 !important;
}
.file-actions button,
.alarm-actions button {
  color:#302b22 !important;
  background:#f3eddf !important;
  border:1px solid #e3d7bd !important;
  text-shadow:none !important;
}
.file-actions button:hover:not(:disabled),
.alarm-actions button:hover:not(:disabled) {
  color:#211d16 !important;
  background:#e9dfca !important;
}
.file-actions button.danger,
.alarm-actions button.danger {
  color:#b4232d !important;
  background:#fde8e8 !important;
  border-color:#efb5b8 !important;
}
.file-actions button.danger:hover:not(:disabled),
.alarm-actions button.danger:hover:not(:disabled) {
  color:#8f1720 !important;
  background:#fbd5d7 !important;
}
/* The final alarm's menu opens upward so it is not clipped by the bottom edge. */
#allist > .item:last-child .alarm-menu[open] .alarm-actions,
#tlist > .item:last-child .alarm-menu[open] .alarm-actions {
  top:auto !important;
  bottom:38px !important;
}


/* Strongly scoped final overrides for program/alarm menus and green checks. */
#today .file-actions button,#alarms .alarm-actions button,#alarms .file-actions button{color:#302b22!important;background:#f3eddf!important;border:1px solid #e3d7bd!important;text-shadow:none!important}
#today .file-actions button.danger,#alarms .alarm-actions button.danger,#alarms .file-actions button.danger{color:#b4232d!important;background:#fde8e8!important;border-color:#efb5b8!important}
#secWhite,#secBlack,#secPanel input[type="checkbox"]{accent-color:#319b65!important}
.field input[type="checkbox"]:checked,.modes input[type="checkbox"]:checked{background:#319b65!important;border-color:#278653!important}
.password-visibility svg{width:21px;height:21px;display:block;margin:auto;fill:none;stroke:currentColor;stroke-width:1.8;stroke-linecap:round;stroke-linejoin:round}

.security-permission-line{display:flex;align-items:center;gap:10px;padding:7px 4px}.security-permission-line input{accent-color:#319b65;width:18px;height:18px}.item input[aria-label="نام نقش"]{max-width:180px;min-width:110px}.file-menu[open] .file-actions{background:#F1EBDD!important;border:1px solid #D8CBB2!important;color:#202020!important;box-shadow:0 10px 28px rgba(0,0,0,.28)!important}.file-menu[open] .file-actions button,.file-actions button{color:#202020!important;background:transparent!important;text-shadow:none!important}.file-menu[open] .file-actions button:hover,.file-actions button:hover{background:#E4D9C5!important;color:#111!important}.file-menu[open] .file-actions button.danger,.file-actions button.danger{color:#C62828!important}.security-permission-line{color:var(--text)}</style>
</head>
<body>
<div class="app">
<aside class="nav">
  <div class="brand">◉ <b>PADHANIS</b><br><span class="muted small">مدیریت هوشمند صدا</span></div>
  <nav id="tabs" aria-label="ناوبری اصلی">
    <a href="#home" class="on"><i aria-hidden="true"><svg viewBox="0 0 24 24"><path d="M3 10.5 12 3l9 7.5V21h-6v-6H9v6H3z"/></svg></i><span>داشبورد</span></a>
    <a href="#alarms"><i aria-hidden="true"><svg viewBox="0 0 24 24"><circle cx="12" cy="13" r="8"/><path d="M12 8v5l3 2M5 3 2.5 5.5M19 3l2.5 2.5"/></svg></i><span>زنگ‌ها و برنامه‌ها</span></a>
    <a href="#files"><i aria-hidden="true"><svg viewBox="0 0 24 24"><path d="M6 3h9l4 4v14H5V3zM9 3v5m3-5v5m3-5v5M9 14h6m-6 3h6"/></svg></i><span>کارت حافظه</span></a>
    <a href="#today"><i aria-hidden="true"><svg viewBox="0 0 24 24"><rect x="3" y="5" width="18" height="16" rx="3"/><path d="M7 3v4m10-4v4M3 10h18m-13 4h3m-3 3h7"/></svg></i><span>برنامه امروز</span></a>
    <a href="#settings"><i aria-hidden="true"><svg viewBox="0 0 24 24"><path d="M12 8a4 4 0 1 0 0 8 4 4 0 0 0 0-8Z"/><path d="m19.4 15 .1.1 1.1 1.8-1.8 3.1-2.1-.5a8 8 0 0 1-1.6.9l-.7 2.1h-3.6l-.7-2.1a8 8 0 0 1-1.6-.9l-2.1.5-1.8-3.1 1.1-1.8a8 8 0 0 1 0-1.9l-1.1-1.8 1.8-3.1 2.1.5a8 8 0 0 1 1.6-.9l.7-2.1h3.6l.7 2.1a8 8 0 0 1 1.6.9l2.1-.5 1.8 3.1-1.1 1.8a8 8 0 0 1 0 1.9Z"/></svg></i><span>تنظیمات</span></a>
    <a href="#connections"><i aria-hidden="true"><svg viewBox="0 0 24 24"><path d="M5 9a11 11 0 0 1 14 0M8 12a6.5 6.5 0 0 1 8 0m-5 4a2 2 0 0 1 2 0M12 19h.01"/></svg></i><span>اتصالات</span></a>
  </nav>
  <div class="navfoot"><div class="small muted">وضعیت دستگاه</div><span id="conn2" class="pill">در حال اتصال…</span><div class="small muted" style="margin-top:10px">اجرای محلی · بدون نیاز به اینترنت</div></div>
</aside>
<main>
  <header class="top"><div class="top-left"><div class="top-title-line"><h1 id="pagetitle">داشبورد</h1><span id="headerClock" class="header-clock" aria-label="ساعت ماژول RTC">--:--</span><button id="globalPlayPause" class="header-transport" type="button" aria-label="پخش یا مکث موسیقی" title="پخش / مکث">▶</button></div><p>کنترل‌کننده صوتی محلی ESP32</p></div><span id="conn" class="pill">در حال اتصال…</span></header>
  <div id="toasts" aria-live="polite"></div>
  <dialog id="secAdminWizard" class="sec-wizard"><form method="dialog" onsubmit="return false"><h2 id="secWizardTitle">مدیریت مدیر</h2><section id="secWizardIdentity"><p class="note">ابتدا مشخصات مدیر را وارد کنید.</p><div class="field"><label for="secWizardName">نام مدیر</label><input id="secWizardName" maxlength="40" required></div><div class="field"><label for="secWizardSurname">نام خانوادگی</label><input id="secWizardSurname" maxlength="40"></div><button id="secWizardNext" type="button" class="primary">مرحله بعد</button></section><section id="secWizardPassword" hidden><p class="note" id="secWizardPasswordNote">در مرحله دوم، رمز مدیریت را وارد کنید.</p><div class="field"><label for="secWizardPw">رمز مشترک مدیران</label><input id="secWizardPw" type="password" autocomplete="current-password" maxlength="32" required></div><div class="formrow"><button id="secWizardBack" type="button">بازگشت</button><button id="secWizardSubmit" type="button" class="primary">تأیید و ادامه</button></div></section><button id="secWizardCancel" type="button">انصراف</button></form></dialog>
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
        <div class="volhead"><label><input class="section-enable" id="volumeEnable" type="checkbox" checked> بلندی صدا (۰ تا ۱۰۰)</label><strong id="vv">—</strong></div>
        <input id="vol" class="volume-range" type="range" min="0" max="100" step="1" value="12" aria-label="بلندی صدا">
        <div class="hint">مقیاس رابط ۰ تا ۱۰۰ است؛ مقدار ۱۰۰ معادل تقویت دیجیتال ۲۰۰٪ است.</div>
        <div id="relaySectionHead" class="quick-relay-head"><label><input class="section-enable" id="relayEnable" type="checkbox" checked> کنترل دستی رله‌ها</label></div>
        <div id="quickRelays" class="quick-relay-grid"><div class="empty">در حال دریافت نام رله‌ها…</div></div>
        <div class="quick-relay-head"><label><input class="section-enable" id="eqLock" type="checkbox" checked> قفل تنظیمات اکولایزر</label></div><div class="volhead"><label for="eqbass">بیس</label><strong id="eqbv">0 dB</strong></div><input id="eqbass" type="range" min="-12" max="12" value="0" step="1"><div class="volhead"><label for="eqmid">میدرنج</label><strong id="eqmv">0 dB</strong></div><input id="eqmid" type="range" min="-12" max="12" value="0" step="1"><div class="volhead"><label for="eqtreble">تریبل</label><strong id="eqtv">0 dB</strong></div><input id="eqtreble" type="range" min="-12" max="12" value="0" step="1"><button id="eqreset" class="primary">ریست اکولایزر</button>
      </article>
      <article class="card"><h2>وضعیت سیستم</h2><dl id="sys" class="sys"><dt>اتصال</dt><dd>در حال بررسی</dd></dl><p class="note">این اطلاعات از فریمور ESP32 دریافت می‌شود. امکاناتی که فریمور ندارد، به‌صورت قابلیت فعال نمایش داده نمی‌شوند.</p></article>
    </div>
    <article class="card"><h2>دسترسی سریع</h2><div class="modes" style="justify-content:flex-start"><button class="primary" onclick="location.hash='#files'">باز کردن کارت حافظه</button><button onclick="location.hash='#settings'">مشاهده تنظیمات</button></div><p class="note">برای کارکرد این صفحه، به شبکه Wi-Fi خود ESP32 وصل شوید و آدرس محلی دستگاه را در مرورگر باز کنید.</p></article>
  </section>
  <section id="player" class="pg">
    <article class="card player"><div class="eyebrow">NOW PLAYING</div><div class="art no-cover"><img id="playerCoverArt" alt="جلد موسیقی" onerror="this.hidden=true;this.parentElement.classList.add('no-cover')" hidden><span class="cover-fallback">♫</span></div><div id="ptrk" class="trk">موسیقی انتخاب نشده</div><div id="pst" class="state">آماده پخش</div><div class="ctl"><button data-a="/prev" title="موسیقی قبلی"><svg viewBox="0 0 24 24"><path d="M5 5v14M19 6 8 12l11 6z"/></svg></button><button data-a="/toggle" class="main" title="پخش / مکث"><svg class="transportIcon2" viewBox="0 0 24 24"><path d="M7 4 20 12 7 20z"/></svg></button><button data-a="/next" title="موسیقی بعدی"><svg viewBox="0 0 24 24"><path d="M19 5v14M5 6l11 6-11 6z"/></svg></button></div><div class="volhead"><label for="seekbar">زمان موسیقی</label><strong id="ptime">00:00 / 00:00</strong></div><input id="seekbar" type="range" min="0" max="100" step="1" value="0" aria-label="جابه‌جایی در موسیقی"><div class="volhead"><label for="pvol">بلندی صدا (۰ تا ۳۸۰٪)</label><strong id="pvv">—</strong></div><input id="pvol" class="volume-range" type="range" min="0" max="100" step="1" value="12"><p class="note">برای جلوگیری از تقه و لگ، تغییر صدا پس از رسیدن درخواست به فریمور اعمال می‌شود. بالاتر از ۱۰۰٪ ممکن است اعوجاج ایجاد کند.</p></article>

    <article class="card"><div class="sectionhead"><h2>انتخاب موسیقی</h2><button onclick="location.hash='#files'">مرور پوشه‌ها</button></div><div id="playerlist" class="list"><div class="empty">برای انتخاب موسیقی، کارت حافظه را باز کنید.</div></div></article>
  </section>
  <section id="alarms" class="pg">
    <article class="card"><h2>ساعت دستگاه</h2><div id="alban" class="banner">در حال بررسی ساعت…</div><form id="clockform" class="formrow"><div class="field full"><label for="clockdt">تاریخ و ساعت</label><input id="clockdt" name="dt" type="datetime-local" step="1" required></div><button class="primary" type="submit">تنظیم ساعت دستگاه</button></form><p class="note">برای حفظ ساعت پس از قطع برق، ماژول DS3231 باید نصب باشد.</p></article>
    <article class="card"><h2>افزودن زنگ</h2><form id="alarmform" class="formrow"><div class="field"><label>نام زنگ</label><input name="alarmName" maxlength="48" value="زنگ جدید" required></div><div class="field"><label>ساعت شروع برنامه و گروه رله</label><input name="alarmTime" type="time" step="1" required></div><div class="field"><label>موسیقی (اختیاری برای برنامه رله‌ای)</label><select id="alarmFile" name="alarmFile"><option value="">در حال بارگذاری فایل‌ها…</option></select></div><div class="field"><label>ساعت پایان گروه رله</label><input name="relayEndTime" type="time" step="1"></div><div class="field full"><label>رله‌های این برنامه</label><div class="modes"><label><input type="checkbox" name="r0"> <span id="relayLabel0">رله ۱</span></label><label><input type="checkbox" name="r1"> <span id="relayLabel1">رله ۲</span></label><label><input type="checkbox" name="r2"> <span id="relayLabel2">رله ۳</span></label><label><input type="checkbox" name="r3"> <span id="relayLabel3">رله ۴</span></label><label><input type="checkbox" name="r4"> <span id="relayLabel4">رله ۵</span></label><label><input type="checkbox" name="r5"> <span id="relayLabel5">رله ۶</span></label><label><input type="checkbox" name="r6"> <span id="relayLabel6">رله ۷</span></label><label><input type="checkbox" name="r7"> <span id="relayLabel7">رله ۸</span></label></div></div><div class="field"><label>الگو</label><select name="schedule" id="schedule"><option value="daily">هر روز</option><option value="workdays">شنبه تا چهارشنبه</option><option value="weekend">پنجشنبه و جمعه</option><option value="custom">روزهای انتخابی</option><option value="once">یک‌بار در تاریخ مشخص</option></select></div><div class="field" id="datefield" hidden><label>تاریخ زنگ یک‌باره</label><input name="alarmDate" type="date"></div><div class="field"><label>تعداد پخش (۱ تا ۲۰)</label><input name="alarmRepeat" type="number" min="1" max="20" value="1" required></div><div class="field"><label>صدای زنگ (۰ تا ۲۰۰٪)</label><input name="alarmGain" type="number" min="0" max="200" step="1" value="50" required></div><div class="field"><label><input name="alarmEnabled" type="checkbox" checked> فعال باشد</label></div><div id="customdays" class="field full" hidden><label>روزهای هفته (شنبه تا جمعه)</label><div class="modes"><label><input type="checkbox" name="d0" checked> ش</label><label><input type="checkbox" name="d1" checked> ی</label><label><input type="checkbox" name="d2" checked> د</label><label><input type="checkbox" name="d3" checked> س</label><label><input type="checkbox" name="d4" checked> چ</label><label><input type="checkbox" name="d5"> پ</label><label><input type="checkbox" name="d6"> ج</label></div></div><button class="uploadbtn" type="submit">ذخیره زنگ</button></form></article>
    <article class="card"><h2>زنگ‌های ذخیره‌شده</h2><div id="allist" class="list"><div class="empty">در حال بارگذاری…</div></div></article>
  </section>
  <section id="files" class="pg">
    <article class="card upload-card"><h2>بارگذاری فایل صوتی از گوشی</h2><p class="note">فقط فایل‌های MP3 از گوشی روی کارت حافظه ذخیره و توسط بلندگوی دستگاه پخش می‌شوند. هنگام بارگذاری، پخش موسیقی متوقف می‌شود.</p><form id="up"><div class="field"><label for="upf">انتخاب موسیقی یا فایل ضبط‌شده</label><input id="upf" type="file" accept=".mp3,audio/mpeg" required></div><button class="uploadbtn" type="submit">بارگذاری در پوشه فعلی</button><progress id="prog" class="progress" max="100" value="0" hidden></progress></form></article>
    <article class="card"><div class="sectionhead"><h2>مدیریت کارت حافظه</h2><div><button id="new-folder">＋ پوشه جدید</button> <button id="refresh-files">↻ تازه‌سازی</button></div></div><div class="modes" id="memory-views"><button type="button" data-memory-view="folder" class="on">پوشه فعلی</button><button type="button" data-memory-view="music">مشاهده همه موزیک‌ها</button><button type="button" data-memory-view="all">مشاهده همه فایل‌ها</button></div><div class="muted small">پوشه فعلی</div><div id="folder" dir="auto">/</div><div id="crumbs" class="crumbs"></div><div id="flist" class="list"><div class="empty">در حال خواندن کارت…</div></div></article>
  </section>
  <section id="today" class="pg"><article class="card"><h2>برنامه امروز</h2><p id="tdate" class="muted"></p><div id="tlist"><div class="banner">برنامه امروز تا زمان اضافه شدن زمان‌بند واقعی و API ساعت در فریمور قابل محاسبه نیست.</div></div></article></section>
  <section id="connections" class="pg">
<article class="card"><h2>شبکه Wi-Fi</h2><p class="note">نام شبکه: <strong id="secPublicSSID">در حال دریافت…</strong></p><p class="note">فهرست دستگاه‌ها عمومی است؛ مدیریت مدیران، فیلترها و تغییر رمز شبکه فقط پس از ورود مدیر فعال می‌شود.</p></article>
<article class="card"><div class="sectionhead"><h2>دستگاه‌های متصل</h2><button id="secRefreshBtn" type="button">↻ تازه‌سازی</button></div><div id="secConnected" class="list"><div class="empty">در حال دریافت…</div></div></article>
<article class="card"><h2>دستگاه‌های ذخیره‌شده</h2><p class="note">نام و نوع دستگاه در حافظه داخلی ESP32 ذخیره می‌شود و پس از قطع برق نیز باقی می‌ماند.</p><div id="secSavedDevices" class="list"><div class="empty">هنوز دستگاهی ذخیره نشده است.</div></div></article>
<article class="card"><h2>ورود مدیر</h2><p class="note">MAC از فهرست دستگاه‌های متصل انتخاب می‌شود؛ لازم نیست آن را دستی بدانید یا وارد کنید.</p><input id="secPwLogin" type="password" autocomplete="current-password" hidden aria-hidden="true"><p id="secAdminHint" class="note">از منوی سه‌نقطه دستگاه خود استفاده کنید.</p></article>
<article class="card" id="secPanel" hidden><div class="sectionhead"><h2>مدیریت مدیران و امنیت</h2></div><h3>شناسایی خودکار مدیر</h3><p class="note">پس از ثبت MAC یک دستگاه در فهرست مدیران، همان دستگاه با اتصال به شبکه به‌صورت خودکار شناسایی می‌شود و تنظیمات برای آن باز می‌ماند. برای لغو این دسترسی، دستگاه را از فهرست مدیران حذف کنید.</p>
<h3>تغییر نام و رمز Wi-Fi</h3><div class="field"><label for="secSSID">نام شبکه</label><input id="secSSID" maxlength="32"></div><div class="field"><label for="secWifiPw">رمز جدید Wi-Fi</label><input id="secWifiPw" type="password" maxlength="63" placeholder="حداقل ۸ نویسه"></div><button id="secSaveWifi" type="button">ذخیره تنظیمات Wi-Fi</button>
<h3>فیلتر دسترسی دستگاه‌ها</h3><div class="security-filter-row"><label for="secWhite"><input id="secWhite" type="checkbox"> <span>✓ فهرست سفید</span><small>فقط دستگاه‌های این فهرست مجاز باشند.</small></label><label for="secBlack"><input id="secBlack" type="checkbox"> <span>✓ فهرست سیاه</span><small>دستگاه‌های این فهرست مسدود شوند.</small></label></div><div id="secLists" class="list"></div>
<h3>مدیران ثبت‌شده</h3><div id="secAdmins" class="list"></div>
<h3>تغییر رمز مشترک مدیران</h3><div class="field"><label for="secOld">رمز فعلی</label><input id="secOld" type="password"></div><div class="field"><label for="secNew">رمز جدید</label><input id="secNew" type="password"></div><div class="field"><label for="secAgain">تکرار رمز جدید</label><input id="secAgain" type="password"></div><button id="secChange" type="button">تغییر رمز مدیران</button>
<h3>بازگردانی دسترسی به حالت عمومی</h3><p class="note">مدیران و فهرست‌های سفید و سیاه پاک می‌شوند؛ اطلاعات Wi-Fi و دستگاه‌های نام‌گذاری‌شده حفظ می‌شوند. تأیید نهایی روی TFT انجام می‌شود.</p><button id="secPublicReset" class="danger" type="button">درخواست بازگردانی عمومی</button></article></section><section id="settings" class="pg">
    <article class="card" id="settingsLockCard"><h2>قفل تنظیمات</h2><label class="lock-setting-label"><input id="settingsLock" type="checkbox"> برای جلوگیری از لمس یا تغییر ناخواسته، این گزینه را فعال کنید تا تمام تنظیمات این صفحه غیرفعال شوند.</label></article>
    <article class="card"><h2>اطلاعات دستگاه</h2><dl id="sinfo" class="sys"></dl></article>
    <article class="card"><h2>ساعت دستگاه (ماژول RTC)</h2><p class="note">ساعت سربرگ از زمان واقعی ماژول RTC خوانده می‌شود و در مرورگر فقط جلو می‌رود؛ برای تازه‌کردن، درخواست خودکار و دقیقه‌ای به ESP32 ارسال نمی‌شود.</p><div class="formrow"><button id="copyRtcClock" type="button">خواندن ساعت خود دستگاه</button><div class="field"><label for="manualRtcDate">تاریخ دستی</label><input id="manualRtcDate" type="date"></div><div class="field"><label for="manualRtcTime">ساعت دستی</label><input id="manualRtcTime" type="time" step="1"></div><button id="setRtcClock" class="primary" type="button">ثبت ساعت دستی در ماژول RTC</button></div></article>

     <article class="card"><h2>نام‌گذاری ۸ رله</h2><form id="relaynames" class="formrow"><div class="field"><label>نام رله ۱</label><input name="relayName0" maxlength="32" required></div><div class="field"><label>نام رله ۲</label><input name="relayName1" maxlength="32" required></div><div class="field"><label>نام رله ۳</label><input name="relayName2" maxlength="32" required></div><div class="field"><label>نام رله ۴</label><input name="relayName3" maxlength="32" required></div><div class="field"><label>نام رله ۵</label><input name="relayName4" maxlength="32" required></div><div class="field"><label>نام رله ۶</label><input name="relayName5" maxlength="32" required></div><div class="field"><label>نام رله ۷</label><input name="relayName6" maxlength="32" required></div><div class="field"><label>نام رله ۸</label><input name="relayName7" maxlength="32" required></div><button class="primary" type="submit">ذخیره نام رله‌ها</button></form><p class="note">PCF8574 با آدرس 0x20، باس مستقل GPIO16 و GPIO17، خروجی active-low.</p><h3>گروه‌بندی رله‌ها</h3><p class="note">رله‌های هم‌گروه با روشن یا خاموش‌شدن هر عضو، هم‌زمان تغییر وضعیت می‌دهند. بدون گروه یعنی کنترل مستقل.</p><form id="relaygroups" class="formrow"><div class="field"><label>رله 1</label><select name="relayGroup0"><option value="0">بدون گروه</option><option value="1">گروه ۱</option><option value="2">گروه ۲</option><option value="3">گروه ۳</option><option value="4">گروه ۴</option></select></div><div class="field"><label>رله 2</label><select name="relayGroup1"><option value="0">بدون گروه</option><option value="1">گروه ۱</option><option value="2">گروه ۲</option><option value="3">گروه ۳</option><option value="4">گروه ۴</option></select></div><div class="field"><label>رله 3</label><select name="relayGroup2"><option value="0">بدون گروه</option><option value="1">گروه ۱</option><option value="2">گروه ۲</option><option value="3">گروه ۳</option><option value="4">گروه ۴</option></select></div><div class="field"><label>رله 4</label><select name="relayGroup3"><option value="0">بدون گروه</option><option value="1">گروه ۱</option><option value="2">گروه ۲</option><option value="3">گروه ۳</option><option value="4">گروه ۴</option></select></div><div class="field"><label>رله 5</label><select name="relayGroup4"><option value="0">بدون گروه</option><option value="1">گروه ۱</option><option value="2">گروه ۲</option><option value="3">گروه ۳</option><option value="4">گروه ۴</option></select></div><div class="field"><label>رله 6</label><select name="relayGroup5"><option value="0">بدون گروه</option><option value="1">گروه ۱</option><option value="2">گروه ۲</option><option value="3">گروه ۳</option><option value="4">گروه ۴</option></select></div><div class="field"><label>رله 7</label><select name="relayGroup6"><option value="0">بدون گروه</option><option value="1">گروه ۱</option><option value="2">گروه ۲</option><option value="3">گروه ۳</option><option value="4">گروه ۴</option></select></div><div class="field"><label>رله 8</label><select name="relayGroup7"><option value="0">بدون گروه</option><option value="1">گروه ۱</option><option value="2">گروه ۲</option><option value="3">گروه ۳</option><option value="4">گروه ۴</option></select></div><button class="primary" type="submit">ذخیره گروه‌بندی رله‌ها</button></form></article>
    <article class="card"><h2>تنظیمات نمایشگر</h2><p class="note">ذخیره در حافظه داخلی ESP32؛ خاموشی بر اساس آخرین حرکت معتبر جوی‌استیک است.</p>
<div class="formrow">
<div class="field"><label for="dispMode">خاموش‌شدن خودکار</label><select id="dispMode"><option value="0">همیشه روشن</option><option value="1">خاموش‌شدن خودکار</option></select></div>
<div class="field"><label for="dispTimeout">مدت بیکاری (دقیقه)</label><input id="dispTimeout" type="number" min="1" max="240" value="5"></div>
<div class="field"><label for="dispBrightness">روشنایی <span id="dispBrightnessValue">—</span></label><input id="dispBrightness" type="range" min="25" max="255" value="180"><small id="dispBrightnessNote" class="hint">وضعیت سخت‌افزار در حال بررسی…</small></div>
<div class="field"><label for="backClicks">رفتار چندکلیک</label><select id="backClicks"><option value="3">سه کلیک: ورود / خروج منو</option></select></div>
<div class="field"><label for="backDirection">جهت BACK فقط داخل منو</label><select id="backDirection"><option value="0" selected>غیرفعال</option><option value="1">UP</option><option value="2">DOWN</option><option value="3">LEFT</option><option value="4">RIGHT</option></select></div>
</div><button id="saveDisplay" class="primary" type="button">ذخیره تنظیمات نمایشگر</button></article>
<article class="card"><h2>کنترل جوی‌استیک</h2><p class="note">برای هر فرمان یک عملکرد انتخاب کن؛ عملکردهای فعال تکراری نیستند. با غیرفعال‌کردن یک فرمان، عملکرد آزادشده دوباره در فهرست فرمان‌های دیگر ظاهر می‌شود. سه کلیک: ورود/خروج منوی اصلی؛ چهار کلیک: ورود/خروج صفحه رله‌ها. تنظیمات در حافظهٔ داخلی ESP32 ذخیره می‌شوند.</p><div id="joyMap" class="list"><div class="empty">در حال خواندن تنظیمات جوی‌استیک…</div></div><p class="note">GPIO34 و GPIO35 و کلید GPIO4 بدون تغییر باقی می‌مانند.</p></article>
<article class="card"><h2>پروفایل منوی TFT</h2><p class="note">عملکرد چهار جهت و کلیک هنگام حضور در منوی فیزیکی؛ مستقل از کنترل موسیقی.</p><div id="joyMenuProfile" class="list"><div class="empty">در حال خواندن پروفایل منو…</div></div></article>
 <article class="card"><h2>پروفایل رله TFT</h2><p class="note">عملکرد چهار جهت و کلیک در صفحه رله‌ها؛ مستقل از دو پروفایل دیگر. سه کلیک برای بازگشت از منو و چهار کلیک برای ورود یا خروج صفحه رله‌ها حفظ می‌شود.</p><div id="joyRelayProfile" class="list"><div class="empty">در حال خواندن پروفایل رله…</div></div></article>
 <article class="card"><h2>آستانه خام جوی‌استیک (ADC 0 تا 4095)</h2><p class="note">مرکز واقعی در شروع دستگاه از ADC کالیبره می‌شود. برای هر جهت آستانه خام فعال و بازگشت مستقل است؛ مقدار اولیه از مرکز با فاصله‌های ۴۵۰ و ۳۰۰ ساخته می‌شود و قابل تغییر است.</p><div id="joySensitivity" class="list"><div class="empty">در حال خواندن آستانه‌ها…</div></div><div class="formrow"><div class="field"><label for="joyDebounce">پایداری حرکت (ms)</label><input id="joyDebounce" type="number" min="30" max="300" value="75"></div><div class="field"><label for="joyNeutral">زمان تشخیص مرکز (ms)</label><input id="joyNeutral" type="number" min="30" max="500" value="100"></div><div class="field"><label for="joyRepeat">فاصله تکرار ولوم (ms)</label><input id="joyRepeat" type="number" min="50" max="500" value="110"></div></div><button id="saveJoySensitivity" class="primary" type="button">ذخیره حساسیت جوی‌استیک</button></article>
    <article class="card"><h2>شخصی‌سازی رنگ بخش‌ها</h2><p class="note">برای هر بخش، رنگ عنوان‌ها و رنگ نوار سربرگ مستقل است. تغییر رنگ در پیش‌نمایش همین صفحه دیده می‌شود.</p><div id="themeColors" class="list"></div><div class="formrow"><button id="copyDeviceTheme" type="button">کپی رنگ‌های نمایشگر همین دستگاه</button><button id="saveTheme" class="primary" type="button">ذخیره رنگ‌ها</button></div><p class="note">کپی، رنگ نوار و نوشته‌های نمایشگر فیزیکی را روی همه بخش‌های رابط وب اعمال می‌کند؛ برای ثبت نهایی، ذخیره را بزنید.</p></article>
    <article class="card"><h2>رنگ‌بندی نمایشگر فیزیکی</h2><p class="note">این دو رنگ فقط روی نمایشگر TFT دستگاه اعمال می‌شوند؛ رنگ‌بندی پنل وب و بخش‌های سایت را تغییر نمی‌دهند. برای انتخاب دقیق، یک تصویر از گالری گوشی باز کنید و روی نقطهٔ رنگ دلخواه بزنید.</p><div class="formrow"><div class="field"><label for="deviceColorTarget">رنگی که می‌خواهید تغییر کند</label><select id="deviceColorTarget"><option value="header">زمینه نوار بالایی PADHANIS</option><option value="brandText">رنگ نوشته PADHANIS</option></select></div><div class="field"><label>قطره‌چکان رنگ</label><input id="deviceColorImage" type="file" accept="image/*" hidden><button id="openColorGallery" type="button"><svg viewBox="0 0 24 24" width="19" height="19" style="vertical-align:-4px;margin-left:6px;fill:none;stroke:currentColor;stroke-width:1.8;stroke-linecap:round;stroke-linejoin:round"><path d="m14 4 6 6M12.5 5.5l6 6-8.5 8.5H4v-6zM4 20h7"/></svg>باز کردن گالری و انتخاب رنگ</button></div></div><canvas id="deviceColorCanvas" class="color-sample-canvas" hidden></canvas><div class="device-color-preview"><span id="deviceColorSwatch" class="device-color-swatch"></span><span id="deviceColorHex">#008B8B</span><span id="deviceColorTargetLabel">زمینه نوار بالایی PADHANIS</span></div><button id="saveDeviceColors" class="primary" type="button">ذخیره رنگ‌های نمایشگر فیزیکی</button></article>
    <article class="card"><h2>تنظیم سریع</h2><p class="muted small">این عمل صدا را روی ۲۵٪ تنظیم می‌کند و حالت پخش را به «یک‌بار» برمی‌گرداند.</p><button id="reset" class="primary">بازگردانی تنظیم پخش</button></article>
    <article class="card"><h2>بازنشانی کارخانه‌ای</h2><p class="note">همه تنظیمات ذخیره‌شده دستگاه، رنگ‌بندی‌ها، تنظیمات نمایشگر و جوی‌استیک، نام رله‌ها، اکولایزر و برنامه‌های آلارم به حالت اولیه برمی‌گردند. فایل‌های موسیقی کارت حافظه حذف نمی‌شوند. پس از تأیید این صفحه، تأیید نهایی باید با جوی‌استیک روی خود دستگاه انجام شود.</p><button id="factoryReset" class="danger" type="button">درخواست بازنشانی کارخانه‌ای</button></article>
  </section>
  <div class="footnote">PADHANIS AUDIO · ESP32 LOCAL WEB INTERFACE</div>
</main>
</div>
<script>
'use strict';
const $=s=>document.querySelector(s), $$=s=>[...document.querySelectorAll(s)];
const h=(t,a,...c)=>{const e=document.createElement(t);for(const k in a||{}){const v=a[k];if(k==='class')e.className=v;else if(k.slice(0,2)==='on')e.addEventListener(k.slice(2),v);else e.setAttribute(k,v)}for(const x of c){if(x instanceof Node)e.append(x);else e.append(document.createTextNode(String(x)))}return e};
const fa=n=>Number(n).toLocaleString('fa-IR');
// Real eye / eye-off icons for password visibility.
(()=>{const eyeOpen='<svg viewBox="0 0 24 24" aria-hidden="true"><path d="M2 12s3.6-7 10-7 10 7 10 7-3.6 7-10 7S2 12 2 12Z"/><circle cx="12" cy="12" r="3"/></svg>';const eyeClosed='<svg viewBox="0 0 24 24" aria-hidden="true"><path d="M3 3l18 18M10.6 5.2A10.8 10.8 0 0 1 12 5c6.4 0 10 7 10 7a17 17 0 0 1-3.1 3.8M6.2 6.2C3.5 8 2 12 2 12s3.6 7 10 7c1.4 0 2.7-.3 3.8-.8"/><path d="M9.9 9.9a3 3 0 0 0 4.2 4.2"/></svg>';document.querySelectorAll('input[type="password"]').forEach(input=>{if(input.dataset.visibilityControl)return;input.dataset.visibilityControl='1';const wrap=document.createElement('span');wrap.className='password-field';input.parentNode.insertBefore(wrap,input);wrap.append(input);const toggle=document.createElement('button');toggle.type='button';toggle.className='password-visibility';toggle.innerHTML=eyeClosed;toggle.setAttribute('aria-label','نمایش رمز');toggle.title='نمایش رمز';toggle.addEventListener('click',()=>{const show=input.type==='password';input.type=show?'text':'password';toggle.innerHTML=show?eyeOpen:eyeClosed;toggle.setAttribute('aria-label',show?'پنهان کردن رمز':'نمایش رمز');toggle.title=show?'پنهان کردن رمز':'نمایش رمز'});wrap.append(toggle)})})();
const MODE=['once','repeat1','repeatall','shuffle'];
let RELAY_NAMES=Array.from({length:8},(_,i)=>'رله '+(i+1));let RELAY_GROUPS=Array(8).fill(0);
const TODO=[];
let S=null,CUR=[],TM=null,AL=[],alOK=null,tmOK=null,q=Promise.resolve(),fails=0,busy=false,F='/',page='home',deviceClockSyncMs=0;
function req(path,o={},ms=7000){const run=()=>{const c=new AbortController(),t=setTimeout(()=>c.abort(),ms),headers=Object.assign({},o.headers||{}),token=localStorage.getItem('padh_admin_token')||sessionStorage.getItem('padh_admin_token')||'';if(token)headers['X-Admin-Token']=token;return fetch(path,Object.assign({signal:c.signal,cache:'no-store'},o,{headers})).finally(()=>clearTimeout(t))};const p=q.then(run,run);q=p.catch(()=>{});return p}
function toast(m,bad=false){const t=h('div',{class:'toast '+(bad?'bad':'good')},m);$('#toasts').append(t);setTimeout(()=>t.remove(),3200)}
function setConn(ok,msg){for(const s of ['#conn','#conn2']){const c=$(s);if(c){c.textContent=msg;c.className='pill '+(ok?'ok':'bad')}}}
function tmText(){return TM?new Intl.DateTimeFormat('fa-IR-u-ca-persian',{dateStyle:'full',timeStyle:'short',timeZone:'UTC'}).format(new Date(Date.UTC(TM.y,TM.m-1,TM.d,TM.h,TM.i,TM.s||0))):(tmOK===false?'نیازمند پشتیبانی ساعت RTC در فریمور':'نامشخص')}
function updateHeaderClock(){
 const el=$('#headerClock');if(!el)return;
 if(!TM){el.textContent='--:--';return}
 const elapsed=deviceClockSyncMs?Math.max(0,Math.floor((performance.now()-deviceClockSyncMs)/1000)):0;
 const deviceDate=new Date(Date.UTC(TM.y,TM.m-1,TM.d,TM.h,TM.i,TM.s||0)+elapsed*1000);
 el.textContent=new Intl.DateTimeFormat('fa-IR',{hour:'2-digit',minute:'2-digit',second:'2-digit',timeZone:'UTC'}).format(deviceDate);
}
updateHeaderClock();setInterval(updateHeaderClock,1000);
$('#globalPlayPause')?.addEventListener('click',async()=>{try{const r=await req('/toggle');if(!r.ok)throw Error();await status()}catch(_){toast('فرمان پخش یا مکث ارسال نشد',true)}});
$('#copyRtcClock')?.addEventListener('click',async()=>{const b=$('#copyRtcClock');b.disabled=true;try{await loadTime();if(!TM)throw Error('rtc');toast('زمان دقیق از ماژول RTC خوانده شد و ساعت سربرگ با همان زمان هماهنگ شد')}catch(e){toast('خواندن ساعت ماژول RTC ناموفق بود',true)}finally{b.disabled=false}});
$('#setRtcClock')?.addEventListener('click',async()=>{const date=$('#manualRtcDate').value,time=$('#manualRtcTime').value;if(!date||!time){toast('تاریخ و ساعت را کامل وارد کنید',true);return}const [y,m,d]=date.split('-').map(Number),[hh,mm,ss=0]=time.split(':').map(Number);const b=$('#setRtcClock');b.disabled=true;try{const r=await req('/api/time',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body:new URLSearchParams({y,m,d,h:hh,i:mm,s:ss})});if(!r.ok)throw Error();await loadTime();toast('تاریخ و ساعت در ماژول RTC ثبت شد')}catch(e){toast('ثبت ساعت در ماژول RTC ناموفق بود',true)}finally{b.disabled=false}});
async function status(){try{const r=await req('/api/status');if(!r.ok)throw Error('status');S=await r.json();fails=0;setConn(true,'متصل');renderHome();if(page==='settings'){renderSettings()}}catch(e){fails++;if(fails>1)S=null;setConn(false,fails>1?'ارتباط با ESP32 قطع است':'در انتظار ESP32…');renderHome()}}
async function loadTime(){try{const r=await req('/api/time');tmOK=r.ok;TM=r.ok?await r.json():null;deviceClockSyncMs=TM?performance.now():0}catch(e){tmOK=false;TM=null;deviceClockSyncMs=0}updateHeaderClock();if(page==='home')renderHome()}
function mmss(ms){ms=Math.max(0,Math.floor((Number(ms)||0)/1000));return String(Math.floor(ms/60)).padStart(2,'0')+':'+String(ms%60).padStart(2,'0')}
function setVolTint(el){if(!el)return;el.style.background='linear-gradient(90deg,#319b65 0%,#319b65 75%,#e69a2d 75%,#e69a2d 87.5%,#cf4545 87.5%,#cf4545 100%)'}
async function setWebVolume(value){value=Math.max(0,Math.min(100,Number(value)||0));try{let r=await req('/volume?v='+value);if(!r.ok)throw Error('volume');await status();return true}catch(_){toast('تغییر بلندی صدا ناموفق بود',true);return false}}
function renderHome(){const ok=!!S;const gp=$('#globalPlayPause');if(gp){gp.textContent=ok&&S.playing?'Ⅱ':'▶';gp.setAttribute('aria-label',ok&&S.playing?'مکث موسیقی':'پخش موسیقی');gp.title=ok&&S.playing?'مکث':'پخش'}if(ok){const dur=Number(S.durationMs)||0,pos=Number(S.positionMs)||0;const bar=$('#homeSeekbar');if(bar&&document.activeElement!==bar)bar.value=dur?Math.min(100,Math.round(pos*100/dur)):0;const tm=$('#homePtime');if(tm)tm.textContent=mmss(pos)+' / '+mmss(dur);const sp=$('#homeSpeed');if(sp)sp.textContent=(Number(S.speed)||1)+'×';const relayMask=Number(S.relayMask)||0;$$('#quickRelays button[data-quick-relay]').forEach(b=>{const active=(relayMask&(1<<Number(b.dataset.quickRelay)))!==0;b.classList.toggle('on',active);b.setAttribute('aria-pressed',active?'true':'false')})}if($('#seekbar')&&ok){const dur=Number(S.durationMs)||0,pos=Number(S.positionMs)||0;if(document.activeElement!==$('#seekbar'))$('#seekbar').value=dur?Math.min(100,Math.round(pos*100/dur)):0;$('#ptime').textContent=mmss(pos)+' / '+mmss(dur)}if($('#eqLock'))$('#eqLock').checked=window.eqLocked!==false;if($('#eqbass')&&ok){if(document.activeElement!==$('#eqbass'))$('#eqbass').value=S.bass||0;if(document.activeElement!==$('#eqmid'))$('#eqmid').value=S.mid||0;if(document.activeElement!==$('#eqtreble'))$('#eqtreble').value=S.treble||0;$('#eqbv').textContent=($('#eqbass').value>0?'+':'')+$('#eqbass').value+' dB';$('#eqmv').textContent=($('#eqmid').value>0?'+':'')+$('#eqmid').value+' dB';$('#eqtv').textContent=($('#eqtreble').value>0?'+':'')+$('#eqtreble').value+' dB'}$('#trk').textContent=ok?(S.track||'هیچ ترکی پخش نمی‌شود'):'—';$('#st').textContent=ok?(S.playing?'در حال پخش':S.paused?'در مکث':'متوقف'):'وضعیت نامشخص';if($('#ptrk'))$('#ptrk').textContent=ok?(S.track||'موسیقی انتخاب نشده'):'—';const playingNow=!!(ok&&S.playing&&!S.paused);const iconPath=playingNow?'M6 4h4v16H6z M14 4h4v16h-4z':'M7 4 20 12 7 20z';const ti=$('#transportIcon');if(ti)ti.innerHTML='<path d="'+iconPath+'"/>';const globalBtn=$('#globalPlayPause');if(globalBtn){globalBtn.textContent=playingNow?'Ⅱ':'▶';globalBtn.setAttribute('aria-label',playingNow?'مکث موسیقی':'پخش موسیقی');globalBtn.title=playingNow?'مکث موسیقی':'پخش موسیقی'}const ti2=$('.transportIcon2');if(ti2)ti2.innerHTML='<path d="'+iconPath+'"/>';if(ok&&S.track){const key=S.trackPath||S.track;if(window.coverKey!==key){window.coverKey=key;['coverArt','playerCoverArt'].forEach(id=>{const im=$('#'+id);if(im){im.onload=()=>{im.hidden=false;im.parentElement.classList.remove('no-cover')};im.onerror=()=>{im.hidden=true;im.parentElement.classList.add('no-cover')};im.hidden=false;im.parentElement.classList.remove('no-cover');im.src='/cover?v='+Date.now()}})}}else{window.coverKey='';['coverArt','playerCoverArt'].forEach(id=>{const im=$('#'+id);if(im){im.hidden=true;im.parentElement.classList.add('no-cover')}})}if($('#pst'))$('#pst').textContent=ok?(S.playing?'در حال پخش':S.paused?'در مکث':'متوقف'):'وضعیت نامشخص';if($('#pvol')&&ok&&document.activeElement!==$('#pvol'))$('#pvol').value=S.volume;if($('#pvv'))$('#pvv').textContent=ok?fa(S.volume)+'٪':'—';$$('#modes button').forEach((b,i)=>b.classList.toggle('on',ok&&S.mode===i));if(ok&&document.activeElement!==$('#vol'))$('#vol').value=S.volume;$('#vv').textContent=ok?fa(S.volume)+'٪':'—';if($('#pvol'))setVolTint($('#pvol'));if($('#vol'))setVolTint($('#vol'));$$('.ctl button,#modes button,#vol').forEach(b=>b.disabled=!ok);applySectionLocks();const dl=$('#sys');dl.replaceChildren();const row=(k,v)=>dl.append(h('dt',{},k),h('dd',{},v));row('اتصال',$('#conn').textContent);if(ok){row('پوشه فعال',S.folder||'/');row('تعداد فایل‌های صوتی',fa(S.count||0));row('کارت حافظه',S.sdTotal!=null?`${fa(S.sdUsed)} از ${fa(S.sdTotal)} مگابایت`:'اطلاعات ظرفیت موجود نیست');if(S.upload)row('بارگذاری','در حال انجام')}row('ساعت و تاریخ',tmText())}
async function act(path){try{const r=await req(path);if(!r.ok)throw Error('request');await status();if(/^\/(play|next|prev|playfile)/.test(path)&&S&&!S.playing&&!S.paused)toast('پخش آغاز نشد؛ فایل یا فهرست پخش را بررسی کنید',true)}catch(e){toast('درخواست ناموفق بود؛ ارتباط ESP32 را بررسی کنید',true)}}
$$('.ctl button').forEach(b=>b.addEventListener('click',()=>act(b.dataset.a)));
if($('#pvol')){$('#pvol').addEventListener('change',async e=>{await setWebVolume(e.target.value)})}
$$('#modes button').forEach(b=>b.addEventListener('click',()=>act('/mode?m='+b.dataset.m)));
$('#vol').addEventListener('input',e=>{$('#vv').textContent=fa(e.target.value)+'٪';setVolTint(e.target)});if($('#pvol'))$('#pvol').addEventListener('input',e=>setVolTint(e.target));
$('#vol').addEventListener('change',async e=>{const v=Math.min(100,Math.max(0,+e.target.value));await setWebVolume(v);if(S&&S.volume!==v)toast('مقدار اعمال‌شده: '+fa(S.volume)+'٪',true)});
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
$('#up').addEventListener('submit',async e=>{e.preventDefault();const f=$('#upf').files[0];if(!f||busy)return;if(!/\.(mp3|m4a|wav)$/i.test(f.name)){toast('فرمت مجاز: MP3، M4A یا WAV',true);return}const pr=$('#prog'),chunkSize=16384;busy=true;pr.hidden=false;pr.value=0;let committed=false;try{for(let offset=0;offset<f.size;offset+=chunkSize){const blob=f.slice(offset,Math.min(f.size,offset+chunkSize));await sendUploadChunk(blob,f.name,offset,f.size);pr.value=Math.round((offset+blob.size)*100/f.size)}const finish=await fetch('/upload-finish?total='+f.size,{method:'POST',cache:'no-store'});if(!finish.ok)throw Error('finish '+finish.status);committed=true;await loadFiles(F);const ok=CUR.some(i=>i.n===f.name);toast(ok?'بارگذاری انجام شد':'فایل روی کارت تأیید نشد؛ نام یا فضای کارت را بررسی کنید',!ok);$('#up').reset()}catch(err){try{await fetch('/upload-cancel',{method:'POST',cache:'no-store'})}catch(_){}toast('بارگذاری کامل نشد؛ '+(err.message||'خطا'),true)}finally{busy=false;pr.hidden=true;if(!committed)pr.value=0}});
function renderQuickRelays(){const box=$('#quickRelays');if(!box)return;box.replaceChildren();const mask=Number(S&&S.relayMask)||0;RELAY_NAMES.forEach((name,i)=>{const b=h('button',{type:'button',class:(mask&(1<<i))?'on':'',title:name,'aria-pressed':(mask&(1<<i))?'true':'false','data-quick-relay':String(i)},name);box.append(b)})}
async function loadRelayNames(){try{const r=await req('/api/relay-names');if(!r.ok)throw Error();const names=await r.json();RELAY_NAMES=Array.from({length:8},(_,i)=>names[i]||('رله '+(i+1)));$$('#relaynames input').forEach((el,i)=>el.value=RELAY_NAMES[i]);RELAY_NAMES.forEach((name,i)=>{const label=$('#relayLabel'+i);if(label)label.textContent=name});renderQuickRelays()}catch(e){renderQuickRelays()}}
async function loadRelayGroups(){try{const r=await req('/api/relay-groups');if(!r.ok)throw Error();const g=await r.json();RELAY_GROUPS=Array.from({length:8},(_,i)=>Number(g[i])||0);$$('#relaygroups select').forEach((el,i)=>el.value=String(RELAY_GROUPS[i]))}catch(e){toast('خواندن گروه‌بندی رله‌ها ناموفق بود',true)}}
document.addEventListener('click',e=>{document.querySelectorAll('details[open]').forEach(d=>{if(!d.contains(e.target))d.open=false});const opened=e.target.closest('details');if(opened&&opened.open)document.querySelectorAll('details[open]').forEach(d=>{if(d!==opened)d.open=false})});
async function loadAlarms(){try{const r=await req('/api/alarms');alOK=r.ok;AL=r.ok?await r.json():[]}catch(e){alOK=false;AL=[]}const b=$('#alban');b.textContent=alOK?'زمان‌بند فعال است.':'خطا در دریافت زمان‌بند';const box=$('#allist');box.replaceChildren();if(!AL.length){box.append(h('div',{class:'empty'},'هنوز زنگی ثبت نشده است.'));return}for(const a of AL){const info=`${a.date||a.schedule||'برنامه تکرارشونده'} · ${a.file||'بدون فایل صوتی'}${a.relayMask?' · رله تا '+(a.endTime||'—'):''} · تکرار ${a.repeat||1}`;const menu=h('details',{class:'alarm-menu'},h('summary',{'aria-label':'گزینه‌های زنگ'},'⋮'),h('div',{class:'alarm-actions'},h('button',{onclick:()=>{menu.open=false;const f=$('#alarmform');f.elements.alarmName.value=a.name;f.elements.alarmTime.value=a.time;f.elements.alarmFile.value=a.file||'';f.elements.relayEndTime.value=a.endTime||'';f.elements.alarmRepeat.value=a.repeat||1;f.elements.alarmGain.value=Math.round((Number(a.gain)||0)*100);f.elements.alarmEnabled.checked=!!a.enabled;f.elements.schedule.value=a.date?'once':(Number(a.days)===127?'daily':Number(a.days)===31?'workdays':Number(a.days)===96?'weekend':'custom');f.elements.alarmDate.value=a.date||'';for(let i=0;i<8;i++)f.elements['r'+i].checked=(Number(a.relayMask||0)&(1<<i))!==0;for(let i=0;i<7;i++)f.elements['d'+i].checked=(Number(a.days||0)&(1<<i))!==0;$('#datefield').hidden=f.elements.schedule.value!=='once';$('#customdays').hidden=f.elements.schedule.value!=='custom';let hid=f.querySelector('[name=editId]');if(!hid){hid=h('input',{type:'hidden',name:'editId'});f.append(hid)}hid.value=a.id;f.querySelector('button[type=submit]').textContent='ذخیره ویرایش';location.hash='#alarms';f.scrollIntoView({behavior:'smooth'});}},'ویرایش'),h('button',{onclick:async()=>{menu.open=false;const n=prompt('نام جدید زنگ:',a.name);if(n&&n.trim()){const r=await req('/alarm/rename',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body:'id='+encodeURIComponent(a.id)+'&name='+encodeURIComponent(n.trim())});if(!r.ok)toast('تغییر نام زنگ انجام نشد',true);await loadAlarms()}}},'تغییر نام'),h('button',{onclick:async()=>{menu.open=false;const r=await req('/alarm/toggle',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body:'id='+encodeURIComponent(a.id)});if(!r.ok)toast('تغییر وضعیت زنگ انجام نشد',true);await loadAlarms()}},a.enabled?'خاموش‌کردن':'روشن‌کردن'),h('button',{class:'danger',onclick:async()=>{menu.open=false;if(confirm('زنگ حذف شود؟')){const r=await req('/alarm/delete',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body:'id='+encodeURIComponent(a.id)});if(!r.ok)toast('حذف زنگ انجام نشد',true);await loadAlarms()}}},'حذف')));const row=h('div',{class:'item'},h('span',{class:'nm'},`${a.name}`,h('small',{},`${a.date||a.schedule||''} · ساعت ${a.time} · ${info}`)),h('span',{class:'pill '+(a.enabled?'ok':'bad')},a.enabled?'فعال':'خاموش'),menu);row.dataset.alarmId=String(a.id);box.append(row)}}
$('#schedule').addEventListener('change',()=>{$('#datefield').hidden=$('#schedule').value!=='once';$('#customdays').hidden=$('#schedule').value!=='custom'});
if($('#clockdt')&&!$('#clockdt').value){const d=new Date();const z=n=>String(n).padStart(2,'0');$('#clockdt').value=d.getFullYear()+'-'+z(d.getMonth()+1)+'-'+z(d.getDate())+'T'+z(d.getHours())+':'+z(d.getMinutes())}
$('#clockform').addEventListener('submit',async e=>{e.preventDefault();const body=new URLSearchParams(new FormData(e.target));try{const r=await req('/clock',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body});if(!r.ok)throw Error();toast('ساعت دستگاه تنظیم شد');await loadTime();await loadAlarms()}catch(_){toast('تنظیم ساعت ناموفق بود',true)}});
$('#relaynames').addEventListener('submit',async e=>{e.preventDefault();const body=new URLSearchParams(new FormData(e.target));try{const r=await req('/relay/names',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body});if(!r.ok)throw Error();toast('نام رله‌ها ذخیره شد')}catch(_){toast('ذخیره نام رله‌ها ناموفق بود',true)}});
$('#relaygroups').addEventListener('submit',async e=>{e.preventDefault();const body=new URLSearchParams(new FormData(e.target));try{const r=await req('/relay/groups',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body});if(!r.ok)throw Error();toast('گروه‌بندی رله‌ها ذخیره شد')}catch(_){toast('ذخیره گروه‌بندی رله‌ها ناموفق بود',true)}});
$('#alarmform').addEventListener('submit',async e=>{e.preventDefault();const fd=new FormData(e.target);const editId=fd.get('editId');if(editId)fd.set('id',editId);const body=new URLSearchParams(fd);try{const r=await req(editId?'/alarm/edit':'/alarm/add',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body});if(!r.ok)throw Error();toast(editId?'تغییرات زنگ ذخیره شد':'زنگ ذخیره شد');e.target.reset();const hid=e.target.querySelector('[name=editId]');if(hid)hid.remove();e.target.querySelector('button[type=submit]').textContent='ذخیره زنگ';await loadAlarms();}catch(_){toast('ذخیره زنگ ناموفق بود',true)}});
async function loadAlarmFiles(){try{const r=await req('/api/mp3');if(!r.ok)throw Error();const files=await r.json(),s=$('#alarmFile');s.replaceChildren(h('option',{value:''},'بدون فایل صوتی'));for(const f of files)s.append(h('option',{value:f},f))}catch(_){$('#alarmFile').replaceChildren(h('option',{value:''},'فهرست فایل ناموفق'))}}
async function renderToday(){await Promise.all([loadTime(),loadAlarms()]);$('#tdate').textContent=tmText();const b=$('#tlist');b.replaceChildren();if(!TM||!alOK){b.append(h('div',{class:'banner'},'برای نمایش برنامه امروز، فریمور باید ساعت واقعی و APIهای /api/time و /api/alarms را ارائه کند. در نسخه فعلی برنامه نمونه ساخته نمی‌شود.'));return}const hm=('0'+TM.h).slice(-2)+':'+('0'+TM.i).slice(-2),ds=`${TM.y}-${('0'+TM.m).slice(-2)}-${('0'+TM.d).slice(-2)}`;const t=AL.filter(a=>a.date?a.date===ds:(Number(a.days||0)&(1<<TM.dow))!==0).sort((a,b)=>a.time.localeCompare(b.time));if(!t.length)b.append(h('div',{class:'empty'},'امروز برنامه‌ای ثبت نشده است.'));t.forEach(a=>{const menu=h('details',{class:'alarm-menu'},h('summary',{'aria-label':'گزینه‌های برنامه'},'⋮'),h('div',{class:'alarm-actions'},h('button',{onclick:async()=>{menu.open=false;location.hash='#alarms';await loadAlarms();const target=document.querySelector('[data-alarm-id="'+a.id+'"]');if(target){target.scrollIntoView({behavior:'smooth',block:'center'});target.classList.add('focus-alarm');setTimeout(()=>target.classList.remove('focus-alarm'),1800)}}},'برو به برنامه')));const row=h('div',{class:'item'},h('span',{class:'nm'},`${a.time} — ${a.name}`,h('small',{},a.file||'')),h('span',{class:'pill '+(a.enabled?'ok':'')},a.enabled?(a.time>hm?'پیش‌رو':'گذشته'):'غیرفعال'),menu);row.dataset.alarmId=String(a.id);b.append(row)})}
function renderSettings(){const dl=$('#sinfo');dl.replaceChildren();const row=(k,v)=>dl.append(h('dt',{},k),h('dd',{},v));row('آدرس محلی',location.host||'مستقیم');row('وضعیت اتصال',$('#conn').textContent);row('API وضعیت','/api/status');row('API فهرست فایل','/api/list');row('فهرست فعال',S?S.folder:'—');row('بلندی صدا',S?fa(S.volume)+'٪':'—');row('ساعت',tmText());row('کارت حافظه',S&&S.sdTotal!=null?`${fa(S.sdUsed)} / ${fa(S.sdTotal)} MB`:'نامشخص')}
const JOY_GESTURES=['حرکت به بالا','حرکت به پایین','حرکت به چپ','حرکت به راست','یک‌بار کلیک'];
const JOY_ACTIONS=[['off','غیرفعال'],['prev','آهنگ قبلی'],['next','آهنگ بعدی'],['voldown','کاهش صدا'],['volup','افزایش صدا'],['toggle','پخش / مکث'],['stop','توقف'],['back','بازگشت از صفحه رله‌ها']];
let joyMapValues=['prev','next','voldown','volup','toggle'];
async function loadDisplaySettings(){try{const r=await req('/api/display');if(!r.ok)throw Error();const d=await r.json();$('#dispMode').value=d.alwaysOn?'0':'1';$('#dispTimeout').value=d.timeoutMin;$('#dispBrightness').value=d.brightness;$('#dispBrightnessValue').textContent=d.brightness;$('#dispBrightness').disabled=!d.brightnessSupported;$('#dispBrightnessNote').textContent=d.brightnessSupported?'روشنایی از طریق پایه نور پس‌زمینه کنترل می‌شود.':'پایه BL در سورس/سیم‌کشی تعریف نشده؛ کنترل روشنایی سخت‌افزاری غیرفعال است.';$('#backClicks').value='3';if($('#backDirection'))$('#backDirection').value=String(d.backDirection??0);}catch(_){toast('خواندن تنظیمات نمایشگر ناموفق بود',true)}}
$('#dispBrightness').addEventListener('input',()=>$('#dispBrightnessValue').textContent=$('#dispBrightness').value);
$('#saveDisplay').addEventListener('click',async()=>{const body=new URLSearchParams({alwaysOn:$('#dispMode').value==='0'?'1':'0',timeoutMin:$('#dispTimeout').value,brightness:$('#dispBrightness').value,backClicks:'3',backDirection:$('#backDirection').value});try{const r=await req('/api/display',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body});if(!r.ok)throw Error();toast('تنظیمات نمایشگر ذخیره شد');await loadDisplaySettings()}catch(_){toast('ذخیره تنظیمات نمایشگر ناموفق بود',true)}});
async function loadJoyMap(){try{const r=await req('/api/joystick');if(!r.ok)throw Error();const j=await r.json();if(Array.isArray(j.map)&&j.map.length===5)joyMapValues=j.map;renderJoyMap()}catch(_){renderJoyMap();toast('خواندن تنظیمات جوی‌استیک ناموفق بود',true)}}
 const MENU_PROFILE_ACTIONS=[["up","حرکت به بالا"],["down","حرکت به پایین"],["left","کاهش / چپ"],["right","افزایش / راست"],["select","انتخاب"],["back","بازگشت"],["off","غیرفعال"]];
 const RELAY_PROFILE_ACTIONS=[["up","حرکت به بالا"],["down","حرکت به پایین"],["left","حرکت به چپ"],["right","حرکت به راست"],["toggle","تغییر وضعیت رله انتخاب‌شده"],["back","بازگشت"],["off","غیرفعال"]];
 let menuProfileValues=["up","down","left","right","select"],relayProfileValues=["up","down","left","right","toggle"];
 async function loadJoystickProfiles(){try{const r=await req("/api/joystick-profiles");if(!r.ok)throw Error();const j=await r.json();if(Array.isArray(j.menu)&&j.menu.length===5)menuProfileValues=j.menu;if(Array.isArray(j.relay)&&j.relay.length===5)relayProfileValues=j.relay;renderJoystickProfiles()}catch(_){renderJoystickProfiles();toast("خواندن پروفایل‌های منو و رله ناموفق بود",true)}}
 function renderProfileMap(hostId,values,actions){const host=$(hostId);if(!host)return;host.replaceChildren();JOY_GESTURES.forEach((g,i)=>{const row=h("div",{class:"item"}),sel=h("select",{"aria-label":g});row.append(h("span",{class:"nm"},g));actions.forEach(([v,label])=>{const o=h("option",{value:v},label);if(values[i]===v)o.selected=true;sel.append(o)});sel.addEventListener("change",()=>{const old=values.slice();values[i]=sel.value;const body=new URLSearchParams();menuProfileValues.forEach((v,n)=>body.set("m"+n,v));relayProfileValues.forEach((v,n)=>body.set("r"+n,v));req("/api/joystick-profiles",{method:"POST",headers:{"Content-Type":"application/x-www-form-urlencoded"},body}).then(r=>{if(!r.ok)throw Error();toast("پروفایل‌های مستقل جوی‌استیک ذخیره شدند")}).catch(()=>{values.splice(0,values.length,...old);renderJoystickProfiles();toast("ذخیره پروفایل جوی‌استیک ناموفق بود",true)})});row.append(sel);host.append(row)})}
 function renderJoystickProfiles(){renderProfileMap("#joyMenuProfile",menuProfileValues,MENU_PROFILE_ACTIONS);renderProfileMap("#joyRelayProfile",relayProfileValues,RELAY_PROFILE_ACTIONS)}
function renderJoyMap(){const host=$('#joyMap');if(!host)return;host.replaceChildren();JOY_GESTURES.forEach((g,i)=>{const row=h('div',{class:'item'});row.append(h('span',{class:'nm'},g));const sel=h('select',{'aria-label':g});const used=joyMapValues.filter((v,n)=>n!==i&&v!=='off');JOY_ACTIONS.forEach(([v,label])=>{if(v==='off'||!used.includes(v)||joyMapValues[i]===v){const o=h('option',{value:v},label);if(joyMapValues[i]===v)o.selected=true;sel.append(o)}});sel.addEventListener('change',async()=>{const old=[...joyMapValues];joyMapValues[i]=sel.value;const body=new URLSearchParams();joyMapValues.forEach((v,n)=>body.set('g'+n,v));try{const r=await req('/api/joystick',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body});if(!r.ok)throw Error();toast('تنظیم جوی‌استیک در حافظه داخلی ESP32 ذخیره شد');renderJoyMap()}catch(_){joyMapValues=old;renderJoyMap();toast('ذخیره تنظیمات جوی‌استیک ناموفق بود',true)}});row.append(sel);host.append(row)});const relay=h('div',{class:'item'});relay.append(h('span',{class:'nm'},'چهار بار کلیک'));relay.append(h('strong',{},'ورود / خروج از صفحه رله‌ها'));host.append(relay)}




const THEME_SECTIONS=[['home','خانه'],['player','پخش‌کننده'],['alarms','آلارم‌ها'],['files','فایل‌ها'],['today','برنامه امروز'],['settings','تنظیمات'],['relays','رله‌ها']];
let themeDraft={};
function applyThemeDraft(){for(const [id] of THEME_SECTIONS){const text=themeDraft[id+'Text'],bar=themeDraft[id+'Bar'];if(text)document.documentElement.style.setProperty('--th-'+id+'-text',text);if(bar)document.documentElement.style.setProperty('--th-'+id+'-bar',bar)}}
async function loadTheme(){
 const host=$('#themeColors');if(!host)return;
 try{const r=await req('/api/theme');if(!r.ok)throw Error();themeDraft=await r.json();host.replaceChildren();
 THEME_SECTIONS.forEach(([id,label])=>{const row=h('div',{class:'item'});row.append(h('strong',{class:'nm'},label));const box=h('div',{class:'formrow'});const text=h('input',{type:'color',value:themeDraft[id+'Text']||'#5d4d2e'});const bar=h('input',{type:'color',value:themeDraft[id+'Bar']||'#eee9dc'});text.addEventListener('input',()=>{themeDraft[id+'Text']=text.value;applyThemeDraft()});bar.addEventListener('input',()=>{themeDraft[id+'Bar']=bar.value;applyThemeDraft()});const f1=h('label',{},'رنگ عنوان و نوشته‌ها');const f2=h('label',{},'رنگ نوار سربرگ');box.append(f1,text,f2,bar);row.append(box);host.append(row)});
 applyThemeDraft();
 }catch(_){host.replaceChildren(h('div',{class:'empty'},'خواندن رنگ‌ها ناموفق بود'))}
}
$('#copyDeviceTheme')?.addEventListener('click',async()=>{try{const r=await req('/api/device-theme');if(!r.ok)throw Error();const d=await r.json();for(const [id] of THEME_SECTIONS){themeDraft[id+'Bar']=d.header||'#008B8B';themeDraft[id+'Text']=d.brandText||'#FFFFFF'}const rows=$('#themeColors').children;THEME_SECTIONS.forEach(([id],i)=>{const inputs=rows[i]?.querySelectorAll('input[type="color"]');if(inputs&&inputs.length===2){inputs[0].value=themeDraft[id+'Text'];inputs[1].value=themeDraft[id+'Bar']}});applyThemeDraft();toast('رنگ‌های نمایشگر دستگاه کپی شدند؛ برای ثبت نهایی ذخیره را بزنید')}catch(_){toast('کپی رنگ‌های نمایشگر ناموفق بود',true)}});
$('#saveTheme').addEventListener('click',async()=>{try{const body=new URLSearchParams();for(const [id] of THEME_SECTIONS){body.set(id+'Text',themeDraft[id+'Text']||'#5d4d2e');body.set(id+'Bar',themeDraft[id+'Bar']||'#eee9dc')}const r=await req('/api/theme',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body});if(!r.ok)throw Error();toast('رنگ‌های بخش‌ها در حافظه ESP32 ذخیره شدند')}catch(_){toast('ذخیره رنگ‌ها ناموفق بود',true)}});
let deviceThemeDraft={header:'#008B8B',brandText:'#FFFFFF'};
function updateDeviceColorPreview(){const target=$('#deviceColorTarget').value;const color=deviceThemeDraft[target]||'#FFFFFF';$('#deviceColorSwatch').style.background=color;$('#deviceColorHex').textContent=color.toUpperCase();$('#deviceColorTargetLabel').textContent=target==='header'?'زمینه نوار بالایی PADHANIS':'رنگ نوشته PADHANIS'}
$('#deviceColorTarget').addEventListener('change',updateDeviceColorPreview);
$('#openColorGallery').addEventListener('click',()=>$('#deviceColorImage').click());
$('#deviceColorImage').addEventListener('change',e=>{const f=e.target.files&&e.target.files[0];if(!f)return;if(!f.type.startsWith('image/')){toast('فایل انتخاب‌شده تصویر نیست',true);return}const url=URL.createObjectURL(f),im=new Image();im.onload=()=>{const maxW=1200,maxH=900,scale=Math.min(1,maxW/im.naturalWidth,maxH/im.naturalHeight);const c=$('#deviceColorCanvas');c.width=Math.max(1,Math.round(im.naturalWidth*scale));c.height=Math.max(1,Math.round(im.naturalHeight*scale));const ctx=c.getContext('2d',{willReadFrequently:true});ctx.drawImage(im,0,0,c.width,c.height);c.hidden=false;URL.revokeObjectURL(url)};im.onerror=()=>{URL.revokeObjectURL(url);toast('باز کردن تصویر ممکن نشد',true)};im.src=url});
$('#deviceColorCanvas').addEventListener('pointerdown',e=>{const c=e.currentTarget;if(c.hidden||!c.width||!c.height)return;const r=c.getBoundingClientRect(),x=Math.max(0,Math.min(c.width-1,Math.floor((e.clientX-r.left)*c.width/r.width))),y=Math.max(0,Math.min(c.height-1,Math.floor((e.clientY-r.top)*c.height/r.height)));try{const d=c.getContext('2d',{willReadFrequently:true}).getImageData(x,y,1,1).data;const hex='#'+[d[0],d[1],d[2]].map(v=>v.toString(16).padStart(2,'0')).join('').toUpperCase();deviceThemeDraft[$('#deviceColorTarget').value]=hex;updateDeviceColorPreview()}catch(_){toast('خواندن رنگ این نقطه ممکن نشد',true)}});
async function loadDeviceColors(){try{const r=await req('/api/device-theme');if(!r.ok)throw Error();deviceThemeDraft=await r.json();updateDeviceColorPreview()}catch(_){toast('خواندن رنگ نمایشگر فیزیکی ناموفق بود',true)}}
$('#saveDeviceColors').addEventListener('click',async()=>{try{const body=new URLSearchParams({header:deviceThemeDraft.header||'#008B8B',brandText:deviceThemeDraft.brandText||'#FFFFFF'});const r=await req('/api/device-theme',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body});if(!r.ok)throw Error();toast('رنگ نوار و نوشته PADHANIS در حافظه دستگاه ذخیره شد')}catch(_){toast('ذخیره رنگ نمایشگر فیزیکی ناموفق بود',true)}});


const JOY_DIRS=['UP','DOWN','LEFT','RIGHT'];
async function loadJoySensitivity(){
 const host=$('#joySensitivity');if(!host)return;
 try{const r=await req('/api/joystick-sensitivity');if(!r.ok)throw Error();const j=await r.json();host.replaceChildren();$('#joyDebounce').value=j.debounceMs??75;$('#joyNeutral').value=j.neutralMs??100;$('#joyRepeat').value=j.repeatMs??110;
 j.items.forEach((v,i)=>{const row=h('div',{class:'item'});const label=h('strong',{},JOY_DIRS[i]);const en=h('input',{type:'checkbox'});en.checked=!!v.enabled;en.dataset.k='e';const t=h('input',{type:'number',min:'0',max:'4095',value:v.trigger});t.dataset.k='t';t.setAttribute('aria-label','آستانه فعال '+JOY_DIRS[i]);const rel=h('input',{type:'number',min:'0',max:'4095',value:v.release});rel.dataset.k='r';rel.setAttribute('aria-label','آستانه بازگشت '+JOY_DIRS[i]);const wrap=h('div',{class:'field'});wrap.append(h('label',{},'فعال'),en,h('label',{},'ADC فعال'),t,h('label',{},'ADC بازگشت'),rel);row.append(label,wrap);host.append(row)});
 host.append(h('div',{class:'hint'},'مرکز کالیبره‌شده: X='+j.centerX+' ، Y='+j.centerY));
 host.dataset.loaded='1';
 }catch(_){host.replaceChildren(h('div',{class:'empty'},'خواندن تنظیمات حساسیت ناموفق بود'))}
}
$('#saveJoySensitivity').addEventListener('click',async()=>{
 const rows=[...$('#joySensitivity').querySelectorAll('.item')];const body=new URLSearchParams();body.set('debounceMs',$('#joyDebounce').value);body.set('neutralMs',$('#joyNeutral').value);body.set('repeatMs',$('#joyRepeat').value);
 try{rows.forEach((row,i)=>{const t=row.querySelector('[data-k="t"]'),r=row.querySelector('[data-k="r"]'),e=row.querySelector('[data-k="e"]');body.set(JOY_DIRS[i].toLowerCase()+'T',t.value);body.set(JOY_DIRS[i].toLowerCase()+'R',r.value);body.set(JOY_DIRS[i].toLowerCase()+'E',e.checked?'1':'0')});
 const r=await req('/api/joystick-sensitivity',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body});if(!r.ok)throw Error();toast('آستانه‌های جوی‌استیک ذخیره شدند');}catch(_){toast('ذخیره آستانه‌ها ناموفق بود؛ ترتیب هیسترزیس را بررسی کن',true)}
});

let seekTimer=null;const seekRequest=async p=>{try{const r=await req('/seek?p='+p);if(!r.ok)throw Error();toast('درخواست جابه‌جایی ارسال شد')}catch(_){toast('جابه‌جایی ناموفق بود؛ فایل ممکن است VBR باشد',true)}};$('#seekbar').addEventListener('change',e=>seekRequest(+e.target.value));$('#homeSeekbar').addEventListener('change',e=>seekRequest(+e.target.value));const SPEED_STEPS=[0.5,1,1.5,2];$('#homeSpeed').addEventListener('click',async()=>{const current=Number(S&&S.speed)||1;const next=SPEED_STEPS[(SPEED_STEPS.indexOf(current)+1+SPEED_STEPS.length)%SPEED_STEPS.length];try{const r=await req('/speed?x='+next);if(!r.ok)throw Error();if(S)S.speed=next;$('#homeSpeed').textContent=next+'×';toast('سرعت پخش: '+next+' برابر')}catch(_){toast('تغییر سرعت پخش انجام نشد',true)}});$('#quickRelays').addEventListener('click',async e=>{const b=e.target.closest('button[data-quick-relay]');if(!b||!S)return;const idx=Number(b.dataset.quickRelay),bit=1<<idx,g=RELAY_GROUPS[idx]||0,members=g?RELAY_GROUPS.reduce((m,x,i)=>x===g?m|(1<<i):m,0):bit,allOn=((Number(S.relayMask)||0)&members)===members,mask=allOn?((Number(S.relayMask)||0)&~members):((Number(S.relayMask)||0)|members),override=((Number(S.manualRelayOverrideMask)||0)|members);b.disabled=true;try{const r=await req('/relay/manual?mask='+mask+'&override='+override);if(!r.ok)throw Error();S.manualRelayMask=mask;S.manualRelayOverrideMask=override;S.relayMask=mask;renderQuickRelays()}catch(_){toast('تغییر وضعیت رله ناموفق بود',true)}finally{b.disabled=false}});let eqSendTimer=null;async function sendEQ(){try{const r=await req('/eq?bass='+$('#eqbass').value+'&mid='+$('#eqmid').value+'&treble='+$('#eqtreble').value);if(!r.ok)throw Error()}catch(_){toast('اعمال زنده اکولایزر ناموفق بود',true)}}['eqbass','eqmid','eqtreble'].forEach(id=>$('#'+id).addEventListener('input',()=>{$('#eqbv').textContent=(+$('#eqbass').value>0?'+':'')+$('#eqbass').value+' dB';$('#eqmv').textContent=(+$('#eqmid').value>0?'+':'')+$('#eqmid').value+' dB';$('#eqtv').textContent=(+$('#eqtreble').value>0?'+':'')+$('#eqtreble').value+' dB';clearTimeout(eqSendTimer);eqSendTimer=setTimeout(sendEQ,180)}));$('#eqreset').addEventListener('click',async()=>{['eqbass','eqmid','eqtreble'].forEach(id=>$('#'+id).value=0);$('#eqbv').textContent=$('#eqmv').textContent=$('#eqtv').textContent='0 dB';await sendEQ()});$('#eqLock').addEventListener('change',e=>{window.eqLocked=e.target.checked;applySectionLocks()});
$('#reset').addEventListener('click',async()=>{if(!confirm('بلندی صدا روی ۲۵٪ و حالت پخش روی «یک‌بار» تنظیم شود؟'))return;await act('/volume?v=25');await act('/mode?m=once')});
$('#factoryReset').addEventListener('click',async()=>{
 if(!confirm('مرحله اول تأیید: تنظیمات دستگاه به حالت کارخانه برگردند؟ برای اجرای نهایی باید روی نمایشگر فیزیکی YES را انتخاب کنید.'))return;
 try{
   const before=await (await req('/api/factory-reset/status')).json();
   const r=await req('/api/factory-reset/request',{method:'POST'});if(!r.ok)throw Error('request');
   toast('درخواست ثبت شد؛ اکنون روی نمایشگر خود دستگاه YES یا NO را انتخاب کنید');
   const started=Date.now();
   while(Date.now()-started<65000){await new Promise(resolve=>setTimeout(resolve,700));const sr=await req('/api/factory-reset/status');if(!sr.ok)throw Error('status');const st=await sr.json();if(!st.pending){
     if(Number(st.generation)>Number(before.generation)){Object.keys(localStorage).filter(k=>k.startsWith('padhanis_')).forEach(k=>localStorage.removeItem(k));['home','player','alarms','files','today','settings','relays'].forEach(id=>{document.documentElement.style.removeProperty('--th-'+id+'-text');document.documentElement.style.removeProperty('--th-'+id+'-bar')});toast('بازنشانی کارخانه‌ای با موفقیت انجام شد');await loadTheme();await loadDeviceColors();await loadDisplaySettings();await loadJoyMap();await loadJoySensitivity();await loadRelayNames();await loadRelayGroups();await loadAlarms();await status();applySectionLocks();}
     else toast('بازنشانی لغو شد یا تأیید فیزیکی انجام نشد',true);
     return;
   }}
   toast('زمان تأیید فیزیکی به پایان رسید',true);
 }catch(_){toast('ثبت یا پیگیری بازنشانی کارخانه‌ای ناموفق بود',true)}
});
function applySectionLocks(){[['seekEnable',['homeSeekbar','seekbar']],['volumeEnable',['vol','pvol']],['relayEnable',['quickRelays']],['eqLock',['eqbass','eqmid','eqtreble','eqreset']]].forEach(([id,ids])=>{const c=$('#'+id);ids.forEach(x=>{const e=$('#'+x);if(e){e.disabled=!!(c&&!c.checked);if(x==='quickRelays')e.classList.toggle('section-disabled',!!(c&&!c.checked));}})});}
function applySettingsLock(){const section=$('#settings'),toggle=$('#settingsLock');if(!section||!toggle)return;const locked=toggle.checked;section.classList.toggle('settings-locked',locked);section.querySelectorAll('.card').forEach(card=>{if(card.id!=='settingsLockCard')card.inert=locked;});}
(()=>{const toggle=$('#settingsLock');if(!toggle)return;toggle.checked=localStorage.getItem('padhanis_settings_locked')==='1';toggle.addEventListener('change',()=>{localStorage.setItem('padhanis_settings_locked',toggle.checked?'1':'0');applySettingsLock();});applySettingsLock();})();
['seekEnable','volumeEnable','relayEnable','eqLock'].forEach(id=>{const el=$('#'+id);if(el){const saved=localStorage.getItem('padhanis_'+id);if(saved!==null)el.checked=saved==='1';el.addEventListener('change',()=>{localStorage.setItem('padhanis_'+id,el.checked?'1':'0');applySectionLocks();});}});
function secGetToken(){return localStorage.getItem('padh_admin_token')||sessionStorage.getItem('padh_admin_token')||'';}function secStoreToken(token){localStorage.setItem('padh_admin_token',token);localStorage.setItem('padh_admin_remember_mac','1');localStorage.removeItem('padh_admin_ask_each');sessionStorage.removeItem('padh_admin_token')}function secClearToken(){localStorage.removeItem('padh_admin_token');sessionStorage.removeItem('padh_admin_token')}async function secEnsureRememberedAdmin(){if(secGetToken())return;try{const r=await fetch('/api/security/auto-login',{method:'POST',cache:'no-store'});const d=await r.json();if(r.ok&&d.token)secStoreToken(d.token)}catch(_){}}function route(){page=(location.hash||'#home').slice(1);if(!$('#'+page))page='home';if(page==='settings'&&!secGetToken()){page='connections';history.replaceState(null,'','#connections');secEnsureRememberedAdmin().then(()=>{if(secGetToken())location.hash='#settings';else toast('این MAC در فهرست مدیران ثبت نشده است؛ ورود مدیر لازم است.',true);});}$$('.pg').forEach(s=>s.classList.toggle('on',s.id===page));$$('#tabs a').forEach(a=>{const on=a.getAttribute('href')==='#'+page;a.classList.toggle('on',on);if(on)a.setAttribute('aria-current','page');else a.removeAttribute('aria-current')});const names={home:'داشبورد',player:'پخش موسیقی',alarms:'زنگ‌ها و برنامه‌ها',files:'مدیریت کارت حافظه',today:'برنامه امروز',connections:'اتصالات',settings:'تنظیمات'};$('#pagetitle').textContent=names[page]||names.home;if(page==='home'){loadRelayNames();loadRelayGroups()}else if(page==='alarms'){loadAlarms();loadAlarmFiles();loadTime();loadRelayNames();loadRelayGroups()}else if(page==='player'){loadFiles()}else if(page==='files')loadFiles();else if(page==='today')renderToday();else if(page==='connections')secRefresh();else if(page==='settings'){renderSettings();loadRelayNames();loadRelayGroups();loadJoyMap();loadJoystickProfiles();loadDisplaySettings();loadJoySensitivity();loadTheme();loadDeviceColors()}}
$$('#tabs a').forEach(a=>a.addEventListener('click',e=>{e.preventDefault();const target=a.getAttribute('href');if(!target)return;if(location.hash===target)route();else location.hash=target;}));addEventListener('hashchange',route);document.addEventListener('visibilitychange',()=>{if(!document.hidden){status();loadTime()}});setInterval(()=>{if(!busy&&!document.hidden)status()},4000);// زمان از RTC خوانده می‌شود؛ نمایشگر با همان نمونه محلی جلو می‌رود و درخواست دوره‌ای ندارد.(async()=>{await status();await loadTime();await loadTheme();await secEnsureRememberedAdmin();route()})();


async function secCall(path,obj){const opt={method:obj?'POST':'GET',headers:{'X-Admin-Token':secGetToken()}};if(obj){opt.headers['Content-Type']='application/x-www-form-urlencoded';opt.body=new URLSearchParams(obj)}return fetch(path,opt)}
function secNode(tag,cls,txt){const n=document.createElement(tag);if(cls)n.className=cls;if(txt!==undefined)n.textContent=txt;return n}
function secAction(label,fn){const b=secNode('button','',label);if(label.includes('حذف'))b.classList.add('danger');b.type='button';b.addEventListener('click',fn);return b}
function secTypeLabel(t){return t==='phone'?'موبایل':t==='laptop'?'لپ‌تاپ':t==='tablet'?'تبلت':'سایر'}
async function secAdminWizard(mac,mode,x={}){const dlg=$('#secAdminWizard'),identity=$('#secWizardIdentity'),password=$('#secWizardPassword'),name=$('#secWizardName'),surname=$('#secWizardSurname'),pw=$('#secWizardPw');$('#secWizardTitle').textContent=mode==='login'?'ورود به‌عنوان مدیر':(mode==='first'?'ثبت اولین مدیر':'افزودن مدیر');$('#secWizardPasswordNote').textContent=mode==='first'?'برای مدیر اصلی یک رمز عبور جدید انتخاب کنید؛ این رمز برای ورود مدیران استفاده می‌شود.':mode==='login'?'رمز مشترک مدیریت را وارد کنید.':'رمز مشترک فعلی مدیران را وارد کنید.';$('#secWizardPw').autocomplete=mode==='first'?'new-password':'current-password';name.value=x.adminName||'';surname.value=x.adminSurname||'';pw.value='';identity.hidden=false;password.hidden=true;return new Promise(resolve=>{let settled=false;const finish=v=>{if(settled)return;settled=true;dlg.close();resolve(v)};$('#secWizardCancel').onclick=()=>finish(false);$('#secWizardNext').onclick=()=>{name.value=name.value.trim();surname.value=surname.value.trim();if(!name.value){toast('نام مدیر الزامی است',true);name.focus();return}identity.hidden=true;password.hidden=false;pw.focus()};$('#secWizardBack').onclick=()=>{password.hidden=true;identity.hidden=false;name.focus()};$('#secWizardSubmit').onclick=async()=>{if(!pw.value){toast('رمز مشترک مدیران را وارد کنید',true);pw.focus();return}const path=mode==='login'?'/api/security/login':'/api/security/enroll';try{const r=await secCall(path,{mac,name:name.value.trim(),surname:surname.value.trim(),password:pw.value,remember:localStorage.getItem('padh_admin_ask_each')==='1'?'0':'1'});const v=await r.json();if(!r.ok)throw Error(v.error||'request_failed');if(v.token)secStoreToken(v.token);finish(true);toast(mode==='login'?'ورود مدیر با موفقیت انجام شد':mode==='first'?'اولین مدیر ثبت شد':'مدیر جدید اضافه شد');secRefresh()}catch(e){const messages={wrong_admin_password:'رمز مدیریت اشتباه است.',device_not_admin:'این دستگاه در فهرست مدیران ثبت نشده است؛ ابتدا باید توسط مدیر اضافه شود.',device_not_connected:'این دستگاه به شبکه متصل نیست.',wrong_security_password:'رمز مشترک مدیران اشتباه است.',invalid_admin_password:'رمز باید بین ۴ تا ۳۲ نویسه باشد.',device_not_connected:'این دستگاه دیگر به شبکه متصل نیست.',admin_name_required:'نام مدیر الزامی است.',save_failed:'ذخیره اطلاعات مدیر ناموفق بود.',already_admin:'این دستگاه از قبل مدیر است.'};toast(messages[e.message]||'عملیات مدیر ناموفق بود؛ اطلاعات را بررسی کنید.',true)}};dlg.showModal()})}
function secAccessDialog(mac,x){const defs=[['پخش و کنترل موسیقی و برنامه‌های صوتی',1],['مشاهده فایل‌های کارت حافظه',2],['مدیریت فایل‌ها: بارگذاری، حذف و تغییر نام',4],['مدیریت زنگ‌ها و آلارم‌ها',8],['کنترل رله‌ها و برنامه‌های زمان‌بندی',16],['تنظیمات دستگاه و نمایشگر',32],['تنظیمات شبکه و امنیت',64],['تنظیم ساعت دستگاه',128]],dlg=document.createElement('dialog');dlg.className='security-access-dialog';dlg.append(secNode('h3','','دسترسی‌های دستگاه: '+(x.name||mac)));const role=document.createElement('input');role.maxLength=32;role.value=x.role||'کاربر عادی';role.placeholder='عنوان نقش (اختیاری)';dlg.append(role);const checks=[];for(const [label,bit] of defs){const line=secNode('label','security-permission-line'),cb=document.createElement('input');cb.type='checkbox';cb.checked=((Number(x.permissions)||0)&bit)!==0;line.append(cb,document.createTextNode(label));dlg.append(line);checks.push([cb,bit])}const actions=secNode('div','dialog-actions');actions.append(secAction('ذخیره دسترسی‌ها',async()=>{let mask=0;for(const [cb,bit] of checks)if(cb.checked)mask|=bit;try{const r=await secCall('/api/security/permissions',{mac,role:role.value.trim()||'کاربر عادی',permissions:String(mask)}),v=await r.json();if(!r.ok||!v.ok)throw Error();dlg.close();dlg.remove();toast('دسترسی‌ها ذخیره شد');secRefresh()}catch(e){toast('ذخیره دسترسی‌ها ناموفق بود',true)}}),secAction('انصراف',()=>{dlg.close();dlg.remove()}));dlg.append(actions);document.body.append(dlg);dlg.showModal()}
function secMenu(mac,x){const d=secNode('details','file-menu'),sum=secNode('summary','','⋮'),box=secNode('div','file-actions');d.append(sum,box);const admin=!!secGetToken();if(admin&&x.known)box.append(secAction('ویرایش نام و نوع',async()=>{const name=prompt('نام این دستگاه را وارد کنید:',x.name||'');if(name===null)return;const type=prompt('نوع دستگاه: phone / laptop / tablet / other',x.type||'other');if(type===null)return;const r=await secCall('/api/security/device',{mac,action:'save',name,type});if(r.ok)secRefresh();else toast('ذخیره دستگاه ناموفق بود',true)}));if(x.admin&&x.connected!==false)box.append(secAction('ورود به‌عنوان مدیر',()=>secAdminWizard(mac,'login',x)));if(x.admin&&admin)box.append(secAction('حذف از مدیران',async()=>{if(confirm('این دستگاه از مدیران حذف شود؟')){const r=await secCall('/api/security/admin/delete',{mac});if(r.ok)secRefresh();else toast('حذف مدیر ناموفق بود',true)}}));else if(x.adminCount===0&&x.connected!==false)box.append(secAction('ثبت اولین مدیر',()=>secAdminWizard(mac,'first',{})));else if(!x.admin&&x.connected!==false)box.append(secAction('افزودن مدیر',()=>secAdminWizard(mac,'add',{})));if(admin&&!x.admin){for(const [flag,list,label] of [['white','white','فهرست سفید'],['black','black','فهرست سیاه'],['employee','employee','فهرست کارمندان']])box.append(secAction((x[flag]?'حذف از ':'افزودن به ')+label,async()=>{const r=await secCall('/api/security/mac',{mac,list,action:x[flag]?'remove':'add'}),v=await r.json().catch(()=>({}));if(r.ok&&v.ok){toast((x[flag]?'از ':'به ')+label+' تغییر کرد.');secRefresh()}else{const errors={list_full:'ظرفیت این فهرست تکمیل است.',storage_write_failed:'ذخیره تغییر در حافظه دستگاه ناموفق بود.',invalid_device_or_list:'دستگاه یا فهرست انتخاب‌شده معتبر نیست.',admin_required:'نشست مدیر معتبر نیست؛ دوباره وارد شوید.'};toast(errors[v.error]||('تغییر عضویت انجام نشد: '+(v.error||('HTTP '+r.status))),true)}}));if(x.known&&x.employee)box.append(secAction('مدیریت دسترسی‌ها',()=>secAccessDialog(mac,x)));}if(admin&&x.known)box.append(secAction('حذف از دستگاه‌های ذخیره‌شده',async()=>{if(confirm('فقط نام، نوع و اطلاعات ذخیره‌شده این دستگاه از حافظه ESP32 حذف شود؟ اتصال Wi-Fi و عضویت در فهرست‌های سفید، سیاه و کارمندان تغییر نمی‌کند.')){const r=await secCall('/api/security/device',{mac,action:'delete'});if(r.ok)secRefresh();else toast('حذف دستگاه ناموفق بود',true)}}));return d}
async function secRefresh(){await secEnsureRememberedAdmin();try{const r=await secCall('/api/security/stations');if(!r.ok)throw Error();const d=await r.json();$('#secPublicSSID').textContent=d.ssid||'—';$('#secAdminHint').textContent=d.adminCount===0?'هنوز مدیری ثبت نشده است؛ اولین مدیر را از منوی سه‌نقطه دستگاه خود ثبت کنید.':'برای ورود، منوی سه‌نقطه دستگاهی را که مدیر است باز کنید.';
 const c=$('#secConnected');c.replaceChildren();if(!d.stations.length)c.append(secNode('div','empty','در حال حاضر دستگاهی متصل نیست.'));
 d.stations.forEach(x=>{const row=secNode('div',x.admin?'item admin-row':'item'),info=secNode('div','nm'),name=secNode('strong','',x.name||'دستگاه ناشناس'),meta=secNode('div','small muted','MAC: '+x.mac+' · IP: '+(x.ip||'—')+' · سیگنال: '+x.rssi+' dBm'+(x.admin?' · مدیر':'')+(x.ip&&x.ip===d.thisClientIp?' · این دستگاه':''));info.append(name,meta);row.append(info,secMenu(x.mac,Object.assign({},x,{adminCount:d.adminCount,white:!!x.white,black:!!x.black,employee:!!x.employee})));c.append(row)});
 const saved=$('#secSavedDevices');saved.replaceChildren();if(!d.saved.length)saved.append(secNode('div','empty','هنوز دستگاهی ذخیره نشده است.'));
 d.saved.forEach(x=>{const row=secNode('div',x.admin?'item admin-row':'item'),info=secNode('div','nm');info.append(secNode('strong','',x.name||'بدون نام'),secNode('div','small muted',secTypeLabel(x.type)+' · '+x.mac+' · '+(x.connected?'متصل':'آفلاین')+(x.admin?' · مدیر':'')));row.append(info,secMenu(x.mac,Object.assign({},x,{known:true,adminCount:d.adminCount,white:!!x.white,black:!!x.black,employee:!!x.employee})));saved.append(row)});
 await secRefreshAdmin()}catch(e){$('#secConnected').replaceChildren(secNode('div','empty','دریافت فهرست دستگاه‌ها ناموفق بود.'))}}
async function secRefreshAdmin(){const token=secGetToken();$('#secPanel').hidden=!token;if(!token)return;try{const r=await secCall('/api/security/list');if(!r.ok)throw Error();const d=await r.json();const sr=await secCall('/api/security/stations');const sd=sr.ok?await sr.json():{stations:[]};const connected=new Set((sd.stations||[]).map(x=>x.mac));$('#secSSID').value=d.ssid||'';$('#secWhite').checked=!!d.whiteOn;$('#secBlack').checked=!!d.blackOn;$('#secLists').replaceChildren();for(const [kind,arr] of [['white',d.white],['black',d.black],['employee',d.employees||[]]]){const card=secNode('div','item');card.append(secNode('strong','',kind==='white'?'فهرست سفید':kind==='black'?'فهرست سیاه':'فهرست کارمندان'));arr.forEach(mac=>{const line=secNode('div','item security-list-member'),label=secNode('span','small',mac),saved=(sd.saved||[]).find(z=>z.mac===mac)||{},menu=secMenu(mac,Object.assign({},saved,{known:!!saved.mac,connected:connected.has(mac),admin:false,adminCount:d.admins.length,white:d.white.includes(mac),black:d.black.includes(mac),employee:(d.employees||[]).includes(mac),listKind:kind})),actions=menu.querySelector('.file-actions');if(kind!=='employee')actions.append(secAction(kind==='white'?'انتقال به فهرست سیاه':'انتقال به فهرست سفید',async()=>{const target=kind==='white'?'black':'white',q=await secCall('/api/security/mac',{mac,list:target,action:'add'}),v=await q.json().catch(()=>({}));if(q.ok&&v.ok)secRefresh();else toast(v.error==='list_full'?'ظرفیت فهرست مقصد تکمیل است.':'انتقال ناموفق بود: '+(v.error||('HTTP '+q.status)),true)}));actions.append(secAction('حذف از این فهرست',async()=>{const q=await secCall('/api/security/mac',{mac,list:kind,action:'remove'});if(q.ok)secRefresh();else toast('حذف از فهرست ناموفق بود',true)}));line.append(label,menu);card.append(line)});$('#secLists').append(card)}$('#secAdmins').replaceChildren();d.admins.forEach(admin=>{const row=secNode('div','item admin-row'),label=[admin.name,admin.surname].filter(Boolean).join(' '),info=secNode('div','nm');info.append(secNode('strong','',label||'مدیر بدون نام'),secNode('div','small muted',admin.mac));row.append(info);if(d.admins.length>1){const menu=secNode('details','file-menu'),sum=secNode('summary','','⋮'),actions=secNode('div','file-actions');menu.append(sum,actions);actions.append(secAction('حذف از مدیران',async()=>{if(!confirm('این دستگاه از مدیران حذف شود؟'))return;const q=await secCall('/api/security/admin/delete',{mac:admin.mac});if(q.ok)secRefresh();else toast('حذف مدیر ناموفق بود',true)}));row.append(menu)}$('#secAdmins').append(row)});}catch(e){secClearToken();$('#secPanel').hidden=true;$('#secAdminHint').textContent='نشست مدیریت فعال نیست. برای بازیابی دسترسی، در فهرست دستگاه‌های متصل، منوی سه‌نقطه دستگاهی را که قبلاً مدیر شده باز کنید و «ورود به‌عنوان مدیر» را بزنید. تا پیش از ورود مدیر، ویرایش نام، تنظیمات Wi-Fi و فهرست‌های سفید و سیاه قفل می‌مانند.';if(page==='settings'){location.hash='#connections';toast('نشست مدیریت منقضی شده است؛ از منوی دستگاه مدیر دوباره وارد شوید.',true)}else toast('نشست مدیریت فعال نیست؛ برای ویرایش دستگاه‌ها ابتدا از منوی سه‌نقطه دستگاه مدیر وارد شوید.',true)}}
$('#secRefreshBtn')?.addEventListener('click',secRefresh);const secAskEach=$('#secAskEachLogin');if(secAskEach){secAskEach.checked=localStorage.getItem('padh_admin_ask_each')==='1';if(secAskEach.checked){const savedToken=secGetToken();if(savedToken)sessionStorage.setItem('padh_admin_token',savedToken);localStorage.removeItem('padh_admin_token')}secAskEach.addEventListener('change',()=>{const token=secGetToken();localStorage.setItem('padh_admin_ask_each',secAskEach.checked?'1':'0');if(secAskEach.checked){if(token)sessionStorage.setItem('padh_admin_token',token);localStorage.removeItem('padh_admin_token')}else{if(token)localStorage.setItem('padh_admin_token',token);sessionStorage.removeItem('padh_admin_token')}toast(secAskEach.checked?'در ورودهای بعدی رمز درخواست می‌شود.':'ورود مدیر روی این مرورگر حفظ می‌شود.');});}
$('#secSaveWifi')?.addEventListener('click',async()=>{const b=$('#secSaveWifi'),old=b.textContent,ssid=$('#secSSID').value.trim(),pw=$('#secWifiPw').value;b.disabled=true;b.textContent='در حال ذخیره…';try{const r=await secCall('/api/security/wifi',{ssid,password:pw});const v=await r.json();if(!r.ok||!v.ok)throw Error(v.error||'save_failed');$('#secWifiPw').value='';toast('نام و رمز جدید ذخیره شد. پس از چند ثانیه شبکه با مشخصات جدید بالا می‌آید؛ فقط در صورت تغییر نام یا رمز، دوباره به شبکه متصل شوید.')}catch(e){toast(e.message==='invalid_wifi'?'نام شبکه یا طول رمز Wi-Fi معتبر نیست.':e.message==='storage_write_failed'?'نوشتن تنظیمات Wi-Fi در حافظه داخلی انجام نشد.':'ذخیره Wi-Fi ناموفق بود؛ نام شبکه و رمز را بررسی کنید.',true)}finally{b.disabled=false;b.textContent=old}});
$('#secWhite')?.addEventListener('change',async e=>{try{const r=await secCall('/api/security/filter',{mode:'white',enabled:e.target.checked?'1':'0'});if(!r.ok)throw Error();$('#secBlack').checked=false;secRefresh()}catch(x){e.target.checked=false;toast('فعال‌سازی فهرست سفید ناموفق بود',true)}});
$('#secBlack')?.addEventListener('change',async e=>{try{const r=await secCall('/api/security/filter',{mode:'black',enabled:e.target.checked?'1':'0'});if(!r.ok)throw Error();$('#secWhite').checked=false;secRefresh()}catch(x){e.target.checked=false;toast('فعال‌سازی فهرست سیاه ناموفق بود',true)}});
$('#secPublicReset')?.addEventListener('click',async()=>{if(!confirm('همه مدیران و فهرست‌های سفید و سیاه پاک شوند؟'))return;try{const r=await secCall('/api/security/public-reset',{});if(!r.ok)throw Error();toast('درخواست ارسال شد؛ روی نمایشگر دستگاه تأیید کنید')}catch(e){toast('درخواست بازگردانی ناموفق بود',true)}});
$('#secChange')?.addEventListener('click',async()=>{try{const n=$('#secNew').value;const r=await secCall('/api/security/password',{current:$('#secOld').value,next:n,repeat:$('#secAgain').value});const v=await r.json();if(!r.ok||!v.ok)throw Error(v.error||'password_change_failed');$('#secPwLogin').value=n;$('#secOld').value=$('#secNew').value=$('#secAgain').value='';toast('رمز مشترک مدیران تغییر کرد')}catch(e){toast(e.message==='invalid_password_change'?'رمز فعلی، تکرار رمز یا طول رمز جدید معتبر نیست.':'تغییر رمز مدیران ناموفق بود؛ ذخیره‌سازی را بررسی کنید.',true)}});
/* خروج از مدیریت از منوی سه‌نقطه دستگاه مدیر انجام می‌شود. */
if(secGetToken())secRefresh();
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
  gain=constrain(gain,0.0f,2.0f);
  float previous; portENTER_CRITICAL(&volumeTargetMux); previous=joystickVolumeTarget; joystickVolumeTarget=gain; portEXIT_CRITICAL(&volumeTargetMux);
  AudioCommand c={}; c.type=AC_SET_VOLUME; c.gain=gain;
  if(queueAudioCommand(c,10)) return true;
  portENTER_CRITICAL(&volumeTargetMux); joystickVolumeTarget=previous; portEXIT_CRITICAL(&volumeTargetMux);
  return false;
}

static bool requestPhysicalVolume(float gain){
  gain=constrain(gain,0.0f,2.0f);
  // Red zone (>175% actual gain) requires explicit confirmation on TFT.
  if(gain>1.75f&&!highVolumeConfirmed){
    if(!physicalConfirmKind)startPhysicalConfirmation(1,gain);
    else if(physicalConfirmKind==1)physicalConfirmVolume=gain;
    return false;
  }
  return requestVolume(gain);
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

  value = constrain(value, 0, 100);
  if(!requestPhysicalVolume(value * 2.0f / 100.0f)){ if(physicalConfirmKind==1){redirectHome();return;} webServer.send(503,"application/json","{\"ok\":false,\"reason\":\"audio-queue-full\"}"); return; }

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
    if (!isSupportedAudioUpload(filename) || filename.length() < 5 ||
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
  float gainPercent=webServer.arg("alarmGain").toFloat(); if(!isfinite(gainPercent))gainPercent=0; gainPercent=constrain(gainPercent,0.0f,380.0f); a.gain=gainPercent/100.0f;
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
  saveManualRelayState();
  webServer.send(202,"application/json","{\"ok\":true}");
}

void handleApiStatus()
{
  String j = "{\"playing\":" + String(playing ? "true" : "false") +
    ",\"paused\":" + String(paused ? "true" : "false") +
    ",\"track\":\"" + jsonEscape(getFileName(currentTrack)) + "\"" +
    ",\"trackPath\":\"" + jsonEscape(currentTrack) + "\"" +
    ",\"folder\":\"" + jsonEscape(currentFolder) + "\"" +
    ",\"index\":" + String(currentIndex) +
    ",\"count\":" + String(playlistCount) +
    ",\"mode\":" + String((int)playMode) +
    ",\"volume\":" + String((int)round(volumeGain * 50.0f)) +
    ",\"positionMs\":" + String((uint32_t)(seekBaseMs + ((playing && !paused) ? (uint32_t)((millis()-trackStartedMs)*playbackSpeed) : 0))) +
    ",\"durationMs\":" + String(trackDurationMs) +
    ",\"speed\":" + String(playbackSpeed,1) +
    ",\"manualRelayMask\":" + String((unsigned)manualRelayMask) +
    ",\"manualRelayOverrideMask\":" + String((unsigned)manualRelayOverrideMask) +
    ",\"relayMask\":" + String((unsigned)relayEffectiveMask) +
    ",\"bass\":" + String(eqBass,1) + ",\"mid\":" + String(eqMid,1) + ",\"treble\":" + String(eqTreble,1) + ",\"eqEnabled\":" + String(eqEnabled ? "true" : "false") +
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
  if(!rtcAvailable){webServer.send(503,"application/json","{\"ok\":false,\"source\":\"rtc_unavailable\"}");return;}
  if(webServer.method()==HTTP_POST){
    int y=webServer.arg("y").toInt(),mo=webServer.arg("m").toInt(),d=webServer.arg("d").toInt();
    int h=webServer.arg("h").toInt(),mi=webServer.arg("i").toInt(),se=webServer.arg("s").toInt();
    if(y<2020||y>2099||mo<1||mo>12||d<1||d>31||h<0||h>23||mi<0||mi>59||se<0||se>59){webServer.send(400,"application/json","{\"ok\":false,\"error\":\"invalid_datetime\"}");return;}
    DateTime dt((uint16_t)y,(uint8_t)mo,(uint8_t)d,(uint8_t)h,(uint8_t)mi,(uint8_t)se);
    rtc.adjust(dt);setSystemClockFromDateTime(dt);clockValid=true;
  }
  if(!clockValid){webServer.send(503,"application/json","{\"ok\":false,\"source\":\"rtc_time_invalid\"}");return;}
  const DateTime dt=rtc.now();char b[180];
  snprintf(b,sizeof(b),"{\"y\":%d,\"m\":%d,\"d\":%d,\"h\":%d,\"i\":%d,\"s\":%d,\"dow\":%d,\"source\":\"rtc\"}",dt.year(),dt.month(),dt.day(),dt.hour(),dt.minute(),dt.second(),(dt.dayOfTheWeek()+1)%7);
  webServer.sendHeader("Cache-Control","no-store");webServer.send(200,"application/json",b);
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

static uint32_t readId3SyncSafe(const uint8_t* b)
{
  return ((uint32_t)(b[0]&0x7F)<<21)|((uint32_t)(b[1]&0x7F)<<14)|
         ((uint32_t)(b[2]&0x7F)<<7)|(uint32_t)(b[3]&0x7F);
}

static uint32_t readId3BigEndian(const uint8_t* b)
{
  return ((uint32_t)b[0]<<24)|((uint32_t)b[1]<<16)|((uint32_t)b[2]<<8)|(uint32_t)b[3];
}

static bool detectCoverMime(const uint8_t* data,size_t size,const char** mimeOut)
{
  if(!data||!mimeOut)return false;
  static const uint8_t pngSig[8]={0x89,'P','N','G',0x0D,0x0A,0x1A,0x0A};
  if(size>=8&&memcmp(data,pngSig,sizeof(pngSig))==0){*mimeOut="image/png";return true;}
  if(size>=3&&data[0]==0xFF&&data[1]==0xD8&&data[2]==0xFF){*mimeOut="image/jpeg";return true;}
  return false;
}

// Extract one bounded ID3v2.3/v2.4 APIC image. The APIC frame is read into
// one allocation; after validating its metadata, the image is compacted in
// place to avoid allocating a second full-size image buffer.
static bool readEmbeddedMp3Cover(const String& trackPath,uint8_t** imageOut,size_t* sizeOut,const char** mimeOut)
{
  if(!imageOut||!sizeOut||!mimeOut)return false;
  *imageOut=nullptr;*sizeOut=0;*mimeOut="image/jpeg";
  File f=SD.open(trackPath,FILE_READ);
  if(!f)return false;

  uint8_t hdr[10];
  if(f.read(hdr,sizeof(hdr))!=(int)sizeof(hdr)||memcmp(hdr,"ID3",3)!=0){f.close();return false;}
  const uint8_t version=hdr[3],tagFlags=hdr[5];
  if(version<3||version>4||(tagFlags&0x80)){f.close();return false;} // unsupported tag-level unsynchronisation
  const uint32_t tagSize=readId3SyncSafe(hdr+6);
  if(tagSize<10||tagSize>2U*1024U*1024U||10ULL+tagSize>f.size()){f.close();return false;}

  uint32_t offset=10,limit=10+tagSize;
  if(tagFlags&0x40)
  {
    uint8_t ext[4];
    if(f.read(ext,4)!=4){f.close();return false;}
    const uint32_t extSize=(version==4)?readId3SyncSafe(ext):readId3BigEndian(ext);
    offset=(version==4)?10+extSize:14+extSize;
    if(offset>limit){f.close();return false;}
  }

  while(offset+10<=limit&&f.seek(offset))
  {
    uint8_t fh[10];
    if(f.read(fh,sizeof(fh))!=(int)sizeof(fh))break;
    if(fh[0]==0)break;
    const uint32_t frameSize=(version==4)?readId3SyncSafe(fh+4):readId3BigEndian(fh+4);
    if(frameSize==0||frameSize>limit-offset-10)break;
    const bool apic=memcmp(fh,"APIC",4)==0;
    // Compressed, encrypted, grouped or frame-unsynchronised APIC payloads
    // are skipped rather than interpreted as raw image bytes.
    if(!apic||(fh[8]!=0)||(fh[9]!=0)||frameSize>196608U){offset+=10+frameSize;continue;}

    uint8_t* payload=(uint8_t*)malloc(frameSize);
    if(!payload)break;
    if(f.read(payload,frameSize)!=(int)frameSize){free(payload);break;}
    size_t i=0;
    const uint8_t encoding=payload[i++];
    if(encoding>3){free(payload);offset+=10+frameSize;continue;}
    const size_t mimeStart=i;
    while(i<frameSize&&payload[i]!=0)++i;
    if(i==mimeStart||i>=frameSize){free(payload);offset+=10+frameSize;continue;}
    ++i; // MIME terminator
    if(i>=frameSize){free(payload);offset+=10+frameSize;continue;}
    ++i; // picture type
    // APIC descriptions can use Latin-1, UTF-8, UTF-16 with BOM or UTF-16BE.
    if(encoding==0||encoding==3)
    {
      while(i<frameSize&&payload[i]!=0)++i;
      if(i>=frameSize){free(payload);offset+=10+frameSize;continue;}
      ++i;
    }
    else
    {
      while(i+1<frameSize&&!(payload[i]==0&&payload[i+1]==0))i+=2;
      if(i+1>=frameSize){free(payload);offset+=10+frameSize;continue;}
      i+=2;
    }
    const size_t imageBytes=frameSize-i;
    const char* detectedMime=nullptr;
    if(imageBytes<16||!detectCoverMime(payload+i,imageBytes,&detectedMime))
    {free(payload);offset+=10+frameSize;continue;}

    memmove(payload,payload+i,imageBytes);
    *imageOut=payload;*sizeOut=imageBytes;*mimeOut=detectedMime;
    f.close();
    return true;
  }
  f.close();
  return false;
}

void handleCoverArt()
{
  if(!currentTrack.length()){webServer.send(404,"text/plain","No track");return;}
  String base=currentTrack;
  const int dot=base.lastIndexOf('.');
  if(dot>base.lastIndexOf('/'))base=base.substring(0,dot);

  const char* exts[]={".jpg",".jpeg",".png"};
  uint8_t* imageData=nullptr;
  size_t imageSize=0;
  const char* mime="image/jpeg";

  if(sdMutex&&xSemaphoreTake(sdMutex,pdMS_TO_TICKS(250))!=pdTRUE)
  {webServer.send(503,"text/plain","SD busy");return;}

  // A valid sidecar image takes priority over embedded ID3 artwork.
  for(uint8_t i=0;i<3;i++)
  {
    const String imagePath=base+exts[i];
    if(!SD.exists(imagePath))continue;
    File f=SD.open(imagePath,FILE_READ);
    if(!f||f.isDirectory()){if(f)f.close();continue;}
    const size_t sz=f.size();
    if(sz==0||sz>196608U){f.close();continue;}
    uint8_t* buf=(uint8_t*)malloc(sz);
    if(!buf){f.close();continue;}
    const size_t got=f.read(buf,sz);
    f.close();
    const char* detectedMime=nullptr;
    if(got==sz&&detectCoverMime(buf,sz,&detectedMime))
    {imageData=buf;imageSize=sz;mime=detectedMime;break;}
    free(buf);
  }

  if(!imageData&&!readEmbeddedMp3Cover(currentTrack,&imageData,&imageSize,&mime))
  {
    if(sdMutex)xSemaphoreGive(sdMutex);
    webServer.send(404,"text/plain","No valid cover art");
    return;
  }
  if(sdMutex)xSemaphoreGive(sdMutex);

  webServer.sendHeader("Cache-Control","public, max-age=3600");
  webServer.setContentLength(imageSize);
  webServer.send(200,mime,"");
  webServer.sendContent((const char*)imageData,imageSize);
  free(imageData);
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

static int TFT_UI_X=5;
static int TFT_UI_W=230;
static int TFT_UI_H=280;
static void loadWebTheme();

void setupTft()
{
  // Read saved brightness before initializing the panel. The backlight is
  // enabled first, then the TFT controller is initialized and draws the UI.
  loadDisplaySettings();
  pinMode(TFT_BACKLIGHT_PIN, OUTPUT);
  // GPIO2 is the active-high TFT backlight enable on this board.
  digitalWrite(TFT_BACKLIGHT_PIN, HIGH);
  setTftBacklight(displayBrightness > 0);
  delay(35);
  tft.init();
  // Explicit controller wake sequence after initialization.
  tft.writecommand(0x11); // SLPOUT
  delay(120);
  tft.writecommand(0x29); // DISPON
  delay(20);

  tft.setRotation(
    TFT_ROTATION
  );

  // Keep this fixed.
  // We are correcting R/B in the browser,
  // not by changing this setting.
  tft.setSwapBytes(
    true
  );

  tft.fillScreen(
    TFT_BLACK
  );
  TFT_UI_W = min(220, max(1, (int)tft.width() - 10));
  TFT_UI_X = max(0, ((int)tft.width() - TFT_UI_W) / 2);
  TFT_UI_H = tft.height();
  loadWebTheme();
  loadDeviceTftColors();
  applyTftBrightness();
  lastValidJoystickActivityMs = millis();

  Serial.print(
    "[TFT] READY: "
  );

  Serial.print(
    tft.width()
  );

  Serial.print(
    " x "
  );

  Serial.println(
    tft.height()
  );
  Serial.printf("[TFT] UI bounds x=%d width=%d height=%d; actual=%dx%d\n",TFT_UI_X,TFT_UI_W,TFT_UI_H,tft.width(),tft.height());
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
void handleRelayGroupsPostLocked(){if(sdMutex)xSemaphoreTake(sdMutex,portMAX_DELAY);handleRelayGroupsPost();if(sdMutex)xSemaphoreGive(sdMutex);}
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


static String colorHex(uint32_t c){char b[8];snprintf(b,sizeof(b),"#%06lX",(unsigned long)(c&0xFFFFFF));return String(b);}
static bool parseColorArg(const String& s,uint32_t& out){if(s.length()!=7||s[0]!='#')return false;String digits=s.substring(1);char* end=nullptr;unsigned long v=strtoul(digits.c_str(),&end,16);if(!end||*end!='\0'||v>0xFFFFFF)return false;out=(uint32_t)v;return true;}
static void loadWebTheme(){if(!webThemePrefs.begin("padh-miui",true))return;for(int i=0;i<7;i++){String tk=String(WEB_SECTION_IDS[i])+"T",bk=String(WEB_SECTION_IDS[i])+"B";webSectionTextColor[i]=webThemePrefs.getUInt(tk.c_str(),webSectionTextColor[i]);webSectionBarColor[i]=webThemePrefs.getUInt(bk.c_str(),webSectionBarColor[i]);}webThemePrefs.end();}
static void handleFactoryResetRequest(){
  if(factoryResetPending || physicalConfirmKind){webServer.send(409,"application/json","{\"ok\":false,\"reason\":\"confirmation_pending\"}");return;}
  factoryResetPending=true;
  startPhysicalConfirmation(2,0.0f);
  webServer.sendHeader("Cache-Control","no-store");
  webServer.send(202,"application/json","{\"ok\":true,\"pendingPhysicalConfirmation\":true}");
}
static void handleFactoryResetStatus(){
  String j="{\"pending\":"+String(factoryResetPending?"true":"false")+",\"generation\":"+String(factoryResetGeneration)+"}";
  webServer.sendHeader("Cache-Control","no-store");webServer.send(200,"application/json",j);
}
static void applyDeviceTftColors(){deviceHeader565=padhanisSwap565(tft.color565((deviceHeaderRgb>>16)&0xFF,(deviceHeaderRgb>>8)&0xFF,deviceHeaderRgb&0xFF));deviceBrandText565=padhanisSwap565(tft.color565((deviceBrandTextRgb>>16)&0xFF,(deviceBrandTextRgb>>8)&0xFF,deviceBrandTextRgb&0xFF));}
static void loadDeviceTftColors(){if(deviceThemePrefs.begin("tft-colors",true)){deviceHeaderRgb=deviceThemePrefs.getUInt("header",deviceHeaderRgb);deviceBrandTextRgb=deviceThemePrefs.getUInt("brand",deviceBrandTextRgb);deviceThemePrefs.end();}applyDeviceTftColors();}
static void handleApiDeviceTheme(){
  if(webServer.method()==HTTP_POST){uint32_t h=0,b=0;if(!webServer.hasArg("header")||!webServer.hasArg("brandText")||!parseColorArg(webServer.arg("header"),h)||!parseColorArg(webServer.arg("brandText"),b)){webServer.send(400,"application/json","{\"ok\":false,\"error\":\"color\"}");return;}if(!deviceThemePrefs.begin("tft-colors",false)){webServer.send(500,"application/json","{\"ok\":false}");return;}bool ok=deviceThemePrefs.putUInt("header",h)>0&&deviceThemePrefs.putUInt("brand",b)>0;deviceThemePrefs.end();if(!ok){webServer.send(500,"application/json","{\"ok\":false}");return;}deviceHeaderRgb=h;deviceBrandTextRgb=b;applyDeviceTftColors();tftMusicFrameReady=false;tftRelayFrameReady=false;musicUiRedrawPending=true;webServer.send(200,"application/json","{\"ok\":true}");return;}
  String j="{\"header\":\""+colorHex(deviceHeaderRgb)+"\",\"brandText\":\""+colorHex(deviceBrandTextRgb)+"\"}";webServer.sendHeader("Cache-Control","no-store");webServer.send(200,"application/json",j);
}

static void handleApiTheme(){
  if(webServer.method()==HTTP_POST){
    uint32_t textColors[7],barColors[7];
    for(int i=0;i<7;i++){String tk=String(WEB_SECTION_IDS[i])+"Text",bk=String(WEB_SECTION_IDS[i])+"Bar";if(!webServer.hasArg(tk)||!webServer.hasArg(bk)||!parseColorArg(webServer.arg(tk),textColors[i])||!parseColorArg(webServer.arg(bk),barColors[i])){webServer.send(400,"application/json","{\"ok\":false,\"error\":\"color\"}");return;}}
    if(!webThemePrefs.begin("padh-miui",false)){webServer.send(500,"application/json","{\"ok\":false}");return;}
    bool ok=true;for(int i=0;i<7;i++){String tk=String(WEB_SECTION_IDS[i])+"T",bk=String(WEB_SECTION_IDS[i])+"B";ok=webThemePrefs.putUInt(tk.c_str(),textColors[i])>0&&ok;ok=webThemePrefs.putUInt(bk.c_str(),barColors[i])>0&&ok;}webThemePrefs.end();
    if(!ok){webServer.send(500,"application/json","{\"ok\":false}");return;}
    memcpy(webSectionTextColor,textColors,sizeof(textColors));memcpy(webSectionBarColor,barColors,sizeof(barColors));webServer.send(200,"application/json","{\"ok\":true}");return;
  }
  String j="{";for(int i=0;i<7;i++){if(i)j+=",";String id=WEB_SECTION_IDS[i];j+="\""+id+"Text\":\""+colorHex(webSectionTextColor[i])+"\",\""+id+"Bar\":\""+colorHex(webSectionBarColor[i])+"\"";}j+="}";
  webServer.sendHeader("Cache-Control","no-store");webServer.send(200,"application/json",j);
}

static void sendDisplaySettingsJson(){
  String j="{\"ok\":true,\"alwaysOn\":"+String(displayAlwaysOn?"true":"false")+
    ",\"timeoutMin\":"+String(displayTimeoutMinutes)+",\"brightness\":"+String(displayBrightness)+
    ",\"brightnessSupported\":"+String(tftBrightnessSupported?"true":"false")+
    ",\"backClicks\":"+String(backGestureClicks)+",\"backDirection\":"+String(physicalBackDirection)+"}";
  webServer.sendHeader("Cache-Control","no-store");webServer.send(200,"application/json",j);
}
static void handleDisplaySettings(){
  if(webServer.method()==HTTP_GET){sendDisplaySettingsJson();return;}
  bool oldA=displayAlwaysOn;uint16_t oldT=displayTimeoutMinutes;uint8_t oldB=displayBrightness,oldC=backGestureClicks,oldD=physicalBackDirection;
  if(webServer.hasArg("alwaysOn"))displayAlwaysOn=webServer.arg("alwaysOn")=="1"||webServer.arg("alwaysOn")=="true";
  if(webServer.hasArg("timeoutMin"))displayTimeoutMinutes=(uint16_t)constrain(webServer.arg("timeoutMin").toInt(),1,240);
  if(webServer.hasArg("brightness")&&tftBrightnessSupported)displayBrightness=(uint8_t)constrain(webServer.arg("brightness").toInt(),25,255);
  if(webServer.hasArg("backClicks"))backGestureClicks=3;
  if(webServer.hasArg("backDirection"))physicalBackDirection=(uint8_t)constrain(webServer.arg("backDirection").toInt(),0,4);
  if(oldA==displayAlwaysOn&&oldT==displayTimeoutMinutes&&oldB==displayBrightness&&oldC==backGestureClicks&&oldD==physicalBackDirection){sendDisplaySettingsJson();return;}
  if(!saveDisplaySettings()){displayAlwaysOn=oldA;displayTimeoutMinutes=oldT;displayBrightness=oldB;backGestureClicks=oldC;physicalBackDirection=oldD;webServer.send(500,"application/json","{\"ok\":false}");return;}
  // The web task must never access the TFT controller directly.
  tftSettingsApplyPending = true;
  sendDisplaySettingsJson();
}

void setupWebServer()
{
  // Fast routes stay completely outside the SD mutex.
  webServer.on("/", HTTP_GET, handleMusicRoot);
  webServer.on("/music", HTTP_GET, handleMusicRoot);
  webServer.on("/play", HTTP_GET, [](){if(!needPermission(SEC_PERM_AUDIO))return;handlePlay();});
  webServer.on("/toggle", HTTP_GET, [](){if(!needPermission(SEC_PERM_AUDIO))return;handlePlayToggle();});
  webServer.on("/pause", HTTP_GET, [](){if(!needPermission(SEC_PERM_AUDIO))return;handlePause();});
  webServer.on("/stop", HTTP_GET, [](){if(!needPermission(SEC_PERM_AUDIO))return;handleStop();});
  webServer.on("/next", HTTP_GET, [](){if(!needPermission(SEC_PERM_AUDIO))return;handleNext();});
  webServer.on("/prev", HTTP_GET, [](){if(!needPermission(SEC_PERM_AUDIO))return;handlePrevious();});
  webServer.on("/playfile", HTTP_GET, [](){if(!needPermission(SEC_PERM_AUDIO))return;handlePlayFile();});
  webServer.on("/mode", HTTP_GET, [](){if(!needPermission(SEC_PERM_AUDIO))return;handleMode();});
  webServer.on("/volume", HTTP_GET, [](){if(!needPermission(SEC_PERM_AUDIO))return;handleVolume();});
  webServer.on("/eq", HTTP_GET, [](){if(!needPermission(SEC_PERM_AUDIO))return;handleEQ();});
  webServer.on("/speed", HTTP_GET, [](){if(!needPermission(SEC_PERM_AUDIO))return;handlePlaybackSpeed();});
  webServer.on("/relay/manual", HTTP_GET, [](){if(!needPermission(SEC_PERM_RELAYS))return;handleManualRelay();});
  webServer.on("/api/status", HTTP_GET, handleApiStatus);
  webServer.on("/api/security/login",HTTP_POST,secLogin);
  webServer.on("/api/security/auto-login",HTTP_POST,secAutoLogin);
  webServer.on("/api/security/enroll",HTTP_POST,secEnroll);
  webServer.on("/api/security/password",HTTP_POST,secPassword);
  webServer.on("/api/security/admin/delete",HTTP_POST,secAdminDelete);
  webServer.on("/api/security/list",HTTP_GET,secList);
  webServer.on("/api/security/mac",HTTP_POST,secMac);
  webServer.on("/api/security/filter",HTTP_POST,secFilter);
  webServer.on("/api/security/wifi",HTTP_POST,secWifi);
  webServer.on("/api/security/public-reset",HTTP_POST,secPublicReset);
  webServer.on("/api/security/stations",HTTP_GET,secStations);
  webServer.on("/api/security/device",HTTP_POST,secDevice);
  webServer.on("/api/security/permissions",HTTP_ANY,secPermissions);
  const char* securityHeaders[]={"X-Admin-Token"};webServer.collectHeaders(securityHeaders,1);
  webServer.on("/api/joystick", HTTP_GET, [](){if(!needAdmin())return;handleApiJoystick();});
  webServer.on("/api/joystick", HTTP_POST, [](){if(!needAdmin())return;handleApiJoystick();});
  webServer.on("/api/joystick-profiles", HTTP_GET, [](){if(!needAdmin())return;handleApiJoystickProfiles();});
  webServer.on("/api/joystick-profiles", HTTP_POST, [](){if(!needAdmin())return;handleApiJoystickProfiles();});
  webServer.on("/api/joystick-sensitivity", HTTP_GET, [](){if(!needAdmin())return;handleApiJoySensitivity();});
  webServer.on("/api/joystick-sensitivity", HTTP_POST, [](){if(!needAdmin())return;handleApiJoySensitivity();});
  webServer.on("/api/theme", HTTP_GET, [](){if(!needAdmin())return;handleApiTheme();});
  webServer.on("/api/theme", HTTP_POST, [](){if(!needAdmin())return;handleApiTheme();});
  webServer.on("/api/device-theme", HTTP_GET, [](){if(!needAdmin())return;handleApiDeviceTheme();});
  webServer.on("/api/device-theme", HTTP_POST, [](){if(!needAdmin())return;handleApiDeviceTheme();});
  webServer.on("/api/display", HTTP_GET, [](){if(!needAdmin())return;handleDisplaySettings();});
  webServer.on("/api/display", HTTP_POST, [](){if(!needAdmin())return;handleDisplaySettings();});
  webServer.on("/api/factory-reset/request", HTTP_POST, [](){if(!needAdmin())return;handleFactoryResetRequest();});
  webServer.on("/api/factory-reset/status", HTTP_GET, handleFactoryResetStatus);
  webServer.on("/api/time", HTTP_GET, [](){if(!needPermission(SEC_PERM_SETTINGS))return;handleApiTime();});
  webServer.on("/api/time", HTTP_POST, [](){if(!needPermission(SEC_PERM_SETTINGS))return;handleApiTime();});
  webServer.on("/api/alarms", HTTP_GET, [](){if(!needPermission(SEC_PERM_ALARMS))return;handleApiAlarms();});
  webServer.on("/api/relay-names", HTTP_GET, [](){if(!needPermission(SEC_PERM_RELAYS))return;handleApiRelayNames();});
  webServer.on("/api/relay-groups", HTTP_GET, [](){if(!needPermission(SEC_PERM_RELAYS))return;handleApiRelayGroups();});
  webServer.on("/api/mp3", HTTP_GET, [](){if(!needPermission(SEC_PERM_FILE_READ))return;handleApiMp3();});
  webServer.on("/api/all-files", HTTP_GET, [](){if(!needPermission(SEC_PERM_FILE_READ))return;handleApiAllFilesLocked();});
  webServer.on("/clock", HTTP_POST, [](){if(!needPermission(SEC_PERM_CLOCK))return;handleClockPost();});

  // SD-backed routes take the mutex only for the duration of their handler.
  webServer.on("/folder", HTTP_GET, [](){if(!needPermission(SEC_PERM_FILE_READ))return;handleFolderLocked();});
  webServer.on("/delete", HTTP_GET, [](){if(!needPermission(SEC_PERM_FILE_MANAGE))return;handleDeleteLocked();});
  webServer.on("/upload", HTTP_POST, [](){if(!needPermission(SEC_PERM_FILE_MANAGE))return;handleUploadChunkDone();}, [](){if(!needPermission(SEC_PERM_FILE_MANAGE))return;handleUploadChunk();});
  webServer.on("/upload-finish", HTTP_POST, [](){if(!needPermission(SEC_PERM_FILE_MANAGE))return;handleUploadFinish();});
  webServer.on("/upload-cancel", HTTP_POST, [](){if(!needPermission(SEC_PERM_FILE_MANAGE))return;handleUploadCancel();});
  webServer.on("/seek", HTTP_GET, [](){if(!needPermission(SEC_PERM_AUDIO))return;handleSeekLocked();});
  webServer.on("/api/list", HTTP_GET, [](){if(!needPermission(SEC_PERM_FILE_READ))return;handleApiList();});
  webServer.on("/cover", HTTP_GET, handleCoverArtLocked);
  webServer.on("/relay/names", HTTP_POST, [](){if(!needPermission(SEC_PERM_RELAYS))return;handleRelayNamesPostLocked();});
  webServer.on("/relay/groups", HTTP_POST, [](){if(!needPermission(SEC_PERM_RELAYS))return;handleRelayGroupsPostLocked();});
  webServer.on("/download", HTTP_GET, [](){if(!needPermission(SEC_PERM_FILE_READ))return;handleDownloadLocked();});
  webServer.on("/rename", HTTP_GET, [](){if(!needPermission(SEC_PERM_FILE_MANAGE))return;handleRenameLocked();});
  webServer.on("/copy", HTTP_GET, [](){if(!needPermission(SEC_PERM_FILE_MANAGE))return;handleCopyLocked();});
  webServer.on("/move", HTTP_GET, [](){if(!needPermission(SEC_PERM_FILE_MANAGE))return;handleMoveLocked();});
  webServer.on("/mkdir", HTTP_GET, [](){if(!needPermission(SEC_PERM_FILE_MANAGE))return;handleMakeFolderLocked();});
  webServer.on("/rmdir", HTTP_GET, [](){if(!needPermission(SEC_PERM_FILE_MANAGE))return;handleRemoveFolderLocked();});
  webServer.on("/alarm/add", HTTP_POST, [](){if(!needPermission(SEC_PERM_ALARMS))return;handleAlarmAddLocked();});
  webServer.on("/alarm/edit", HTTP_POST, [](){if(!needPermission(SEC_PERM_ALARMS))return;handleAlarmAddLocked();});
  webServer.on("/alarm/delete", HTTP_POST, [](){if(!needPermission(SEC_PERM_ALARMS))return;handleAlarmDeleteLocked();});
  webServer.on("/alarm/toggle", HTTP_POST, [](){if(!needPermission(SEC_PERM_ALARMS))return;handleAlarmToggleLocked();});
  webServer.on("/alarm/rename", HTTP_POST, [](){if(!needPermission(SEC_PERM_ALARMS))return;handleAlarmRenameLocked();});
  webServer.onNotFound(handleNotFound);

  webServer.begin();

  Serial.println(
    "[WEB] Server started"
  );
}


// ==================== USER JOYSTICK MAPPING ====================
// Mapping is stored in ESP32 NVS (flash), independent of the SD card.
Preferences joystickPrefs;
const char* joyActionNames[8]={"prev","next","voldown","volup","toggle","stop","off","back"};
// Default: up=volume up, down=volume down, left=previous, right=next, press=play/pause.
uint8_t joyActionMap[5]={3,2,0,1,4};
int8_t joyActionFromName(const String& n){for(int i=0;i<8;i++)if(n==joyActionNames[i])return i;return -1;}
uint8_t joyMenuMap[5]={0,1,2,3,4};
uint8_t joyRelayMap[5]={0,1,2,3,4};
static const char* joyMenuActionNames[7]={"up","down","left","right","select","back","off"};
static const char* joyRelayActionNames[7]={"up","down","left","right","toggle","back","off"};
void loadJoystickProfiles(){
  uint8_t m[5],r[5];
  if(!joystickPrefs.begin("padhanis",true))return;
  size_t nm=joystickPrefs.getBytes("joymenu",m,sizeof(m));
  size_t nr=joystickPrefs.getBytes("joyrelay",r,sizeof(r));
  joystickPrefs.end();
  if(nm==sizeof(m)){bool ok=true;for(uint8_t v:m)if(v>6)ok=false;if(ok)memcpy(joyMenuMap,m,sizeof(m));}
  if(nr==sizeof(r)){bool ok=true;for(uint8_t v:r)if(v>6)ok=false;if(ok)memcpy(joyRelayMap,r,sizeof(r));}
}
bool saveJoystickProfiles(){
  if(!joystickPrefs.begin("padhanis",false))return false;
  bool ok=joystickPrefs.putBytes("joymenu",joyMenuMap,sizeof(joyMenuMap))==sizeof(joyMenuMap);
  ok=(joystickPrefs.putBytes("joyrelay",joyRelayMap,sizeof(joyRelayMap))==sizeof(joyRelayMap))&&ok;
  joystickPrefs.end();return ok;
}
void loadJoystickConfig(){
  uint8_t stored[5];
  if(!joystickPrefs.begin("padhanis", true))return;
  size_t n=joystickPrefs.getBytes("joymap",stored,sizeof(stored));
  joystickPrefs.end();
  if(n!=sizeof(stored))return;
  for(int i=0;i<5;i++)if(stored[i]>7)return;

  // Migrate only the firmware's former factory mapping. Any user-customized
  // mapping is preserved exactly as saved in NVS.
  const bool oldFactoryMap=stored[0]==0&&stored[1]==1&&stored[2]==2&&stored[3]==3&&stored[4]==4;
  if(oldFactoryMap){
    joyActionMap[0]=3; // up: volume up
    joyActionMap[1]=2; // down: volume down
    joyActionMap[2]=0; // left: previous track
    joyActionMap[3]=1; // right: next track
    joyActionMap[4]=4; // press: play/pause
    if(joystickPrefs.begin("padhanis",false)){
      joystickPrefs.putBytes("joymap",joyActionMap,sizeof(joyActionMap));
      joystickPrefs.end();
    }
    return;
  }
  for(int i=0;i<5;i++)joyActionMap[i]=stored[i];
}
bool saveJoystickConfig(){
  if(!joystickPrefs.begin("padhanis", false))return false;
  size_t n=joystickPrefs.putBytes("joymap",joyActionMap,sizeof(joyActionMap));
  joystickPrefs.end();
  return n==sizeof(joyActionMap);
}

static void setDefaultJoyThresholds(){
  joyTriggerRaw[0]=(uint16_t)constrain(joyCenterY-450,0,4095);
  joyTriggerRaw[1]=(uint16_t)constrain(joyCenterY+450,0,4095);
  joyTriggerRaw[2]=(uint16_t)constrain(joyCenterX-450,0,4095);
  joyTriggerRaw[3]=(uint16_t)constrain(joyCenterX+450,0,4095);
  joyReleaseRaw[0]=(uint16_t)constrain(joyCenterY-300,0,4095);
  joyReleaseRaw[1]=(uint16_t)constrain(joyCenterY+300,0,4095);
  joyReleaseRaw[2]=(uint16_t)constrain(joyCenterX-300,0,4095);
  joyReleaseRaw[3]=(uint16_t)constrain(joyCenterX+300,0,4095);
}
static void loadJoyThresholdSettings(){
  setDefaultJoyThresholds();
  if(joyThresholdPrefs.begin("joysens",true)){
    uint16_t t[4],r[4];uint8_t mask=0x0F;
    size_t nt=joyThresholdPrefs.getBytes("trig",t,sizeof(t));
    size_t nr=joyThresholdPrefs.getBytes("rel",r,sizeof(r));
    mask=joyThresholdPrefs.getUChar("en",0x0F);
    joyDebounceMs=constrain(joyThresholdPrefs.getUShort("dbnc",75),(uint16_t)30,(uint16_t)300);
    joyNeutralStableMs=constrain(joyThresholdPrefs.getUShort("neut",100),(uint16_t)30,(uint16_t)500);
    joyRepeatMs=constrain(joyThresholdPrefs.getUShort("rep",110),(uint16_t)50,(uint16_t)500);
    joyThresholdPrefs.end();
    if(nt==sizeof(t)&&nr==sizeof(r)){
      bool valid=true;
      for(int i=0;i<4;i++){
        const int center=(i<2)?joyCenterY:joyCenterX;
        if(t[i]>4095||r[i]>4095)valid=false;
        if(i==0||i==2){if(!((int)t[i]+50<=(int)r[i]&&(int)r[i]<center-20))valid=false;}
        else {if(!((int)t[i]>=(int)r[i]+50&&(int)r[i]>center+20))valid=false;}
      }
      if(valid){memcpy(joyTriggerRaw,t,sizeof(t));memcpy(joyReleaseRaw,r,sizeof(r));}
    }
    for(int i=0;i<4;i++)joyDirectionEnabled[i]=(mask&(1U<<i))!=0;
  }
  joyThresholdsLoaded=true;
}
static bool saveJoyThresholdSettings(){
  if(!joyThresholdPrefs.begin("joysens",false))return false;
  uint8_t mask=0;for(int i=0;i<4;i++)if(joyDirectionEnabled[i])mask|=(1U<<i);
  bool ok=joyThresholdPrefs.putBytes("trig",joyTriggerRaw,sizeof(joyTriggerRaw))==sizeof(joyTriggerRaw);
  ok=joyThresholdPrefs.putBytes("rel",joyReleaseRaw,sizeof(joyReleaseRaw))==sizeof(joyReleaseRaw)&&ok;
  ok=joyThresholdPrefs.putUChar("en",mask)>0&&ok;
  ok=joyThresholdPrefs.putUShort("dbnc",joyDebounceMs)>0&&ok;
  ok=joyThresholdPrefs.putUShort("neut",joyNeutralStableMs)>0&&ok;
  ok=joyThresholdPrefs.putUShort("rep",joyRepeatMs)>0&&ok;
  joyThresholdPrefs.end();return ok;
}
static void handleApiJoySensitivity(){
  if(webServer.method()==HTTP_POST){
    uint16_t trig[4],rel[4];bool en[4];
    if(!webServer.hasArg("debounceMs")||!webServer.hasArg("neutralMs")||!webServer.hasArg("repeatMs")){webServer.send(400,"application/json","{\"ok\":false,\"error\":\"timing\"}");return;}
    int db=webServer.arg("debounceMs").toInt(),ne=webServer.arg("neutralMs").toInt(),rp=webServer.arg("repeatMs").toInt();
    if(db<30||db>300||ne<30||ne>500||rp<50||rp>500){webServer.send(400,"application/json","{\"ok\":false,\"error\":\"timing_range\"}");return;}
    uint16_t oldDb=joyDebounceMs,oldNe=joyNeutralStableMs,oldRp=joyRepeatMs;
    const char* names[4]={"up","down","left","right"};
    for(int i=0;i<4;i++){
      String tk=String(names[i])+"T",rk=String(names[i])+"R",ek=String(names[i])+"E";
      if(!webServer.hasArg(tk)||!webServer.hasArg(rk)||!webServer.hasArg(ek)){webServer.send(400,"application/json","{\"ok\":false,\"error\":\"missing\"}");return;}
      int tv=webServer.arg(tk).toInt(),rv=webServer.arg(rk).toInt();
      if(tv<0||tv>4095||rv<0||rv>4095){webServer.send(400,"application/json","{\"ok\":false,\"error\":\"range\"}");return;}
      trig[i]=(uint16_t)tv;rel[i]=(uint16_t)rv;en[i]=webServer.arg(ek)=="1";
      // Enforce correct side of the calibrated center and a 50-count minimum hysteresis gap.
      int center=(i<2)?joyCenterY:joyCenterX;
      bool valid=(i==0||i==2)?(trig[i]+50<=rel[i] && rel[i]<center-20)
                                  :(trig[i]>=rel[i]+50 && rel[i]>center+20);
      if(!valid){webServer.send(400,"application/json","{\"ok\":false,\"error\":\"hysteresis_or_center\"}");return;}
    }
    uint16_t ot[4],orr[4];bool oe[4];memcpy(ot,joyTriggerRaw,sizeof(ot));memcpy(orr,joyReleaseRaw,sizeof(orr));memcpy(oe,joyDirectionEnabled,sizeof(oe));
    portENTER_CRITICAL(&joyConfigMux);
    memcpy(joyTriggerRaw,trig,sizeof(trig));memcpy(joyReleaseRaw,rel,sizeof(rel));memcpy(joyDirectionEnabled,en,sizeof(en));
    joyDebounceMs=(uint16_t)db;joyNeutralStableMs=(uint16_t)ne;joyRepeatMs=(uint16_t)rp;
    portEXIT_CRITICAL(&joyConfigMux);
    if(!saveJoyThresholdSettings()){
      portENTER_CRITICAL(&joyConfigMux);
      memcpy(joyTriggerRaw,ot,sizeof(ot));memcpy(joyReleaseRaw,orr,sizeof(orr));memcpy(joyDirectionEnabled,oe,sizeof(oe));
      joyDebounceMs=oldDb;joyNeutralStableMs=oldNe;joyRepeatMs=oldRp;
      portEXIT_CRITICAL(&joyConfigMux);
      webServer.send(500,"application/json","{\"ok\":false}");return;
    }
    webServer.send(200,"application/json","{\"ok\":true}");return;
  }
  String j="{\"centerX\":"+String(joyCenterX)+",\"centerY\":"+String(joyCenterY)+",\"debounceMs\":"+String(joyDebounceMs)+",\"neutralMs\":"+String(joyNeutralStableMs)+",\"repeatMs\":"+String(joyRepeatMs)+",\"items\":[";
  for(int i=0;i<4;i++){if(i)j+=",";j+="{\"trigger\":"+String(joyTriggerRaw[i])+",\"release\":"+String(joyReleaseRaw[i])+",\"enabled\":"+String(joyDirectionEnabled[i]?"true":"false")+"}";}
  j+="]}";webServer.sendHeader("Cache-Control","no-store");webServer.send(200,"application/json; charset=utf-8",j);
}

void handleApiJoystick(){
  if(webServer.method()==HTTP_POST){
    uint8_t proposed[5];
    bool used[8]={false,false,false,false,false,false,false,false};for(int i=0;i<5;i++){String k="g"+String(i);if(!webServer.hasArg(k.c_str())){webServer.send(400,"application/json","{\"ok\":false}");return;}int a=joyActionFromName(webServer.arg(k.c_str()));if(a<0){webServer.send(400,"application/json","{\"ok\":false,\"error\":\"invalid\"}");return;}if(a!=6&&used[a]){webServer.send(400,"application/json","{\"ok\":false,\"error\":\"duplicate\"}");return;}if(a!=6)used[a]=true;proposed[i]=(uint8_t)a;}
    uint8_t old[5];portENTER_CRITICAL(&joyConfigMux);memcpy(old,joyActionMap,sizeof(old));memcpy(joyActionMap,proposed,sizeof(proposed));portEXIT_CRITICAL(&joyConfigMux);
    if(!saveJoystickConfig()){portENTER_CRITICAL(&joyConfigMux);memcpy(joyActionMap,old,sizeof(old));portEXIT_CRITICAL(&joyConfigMux);webServer.send(500,"application/json","{\"ok\":false}");return;}
    webServer.send(200,"application/json","{\"ok\":true}");return;
  }
  String j="{\"map\":[";for(int i=0;i<5;i++){if(i)j+=',';j+=(char)34;j+=joyActionNames[joyActionMap[i]];j+=(char)34;}j+="]}";
  webServer.sendHeader("Cache-Control","no-store");webServer.send(200,"application/json; charset=utf-8",j);
}
void handleApiJoystickLocked(){if(sdMutex)xSemaphoreTake(sdMutex,portMAX_DELAY);handleApiJoystick();if(sdMutex)xSemaphoreGive(sdMutex);}
static void handleApiJoystickProfiles(){
  if(webServer.method()==HTTP_POST){
    uint8_t m[5],r[5];
    for(int i=0;i<5;i++){
      String mk="m"+String(i),rk="r"+String(i);
      if(!webServer.hasArg(mk)||!webServer.hasArg(rk)){webServer.send(400,"application/json","{\"ok\":false,\"error\":\"missing\"}");return;}
      int mv=-1,rv=-1;
      for(int k=0;k<7;k++){if(webServer.arg(mk)==joyMenuActionNames[k])mv=k;if(webServer.arg(rk)==joyRelayActionNames[k])rv=k;}
      if(mv<0||rv<0){webServer.send(400,"application/json","{\"ok\":false,\"error\":\"invalid\"}");return;}
      m[i]=(uint8_t)mv;r[i]=(uint8_t)rv;
    }
    uint8_t oldM[5],oldR[5];
    portENTER_CRITICAL(&joyConfigMux);memcpy(oldM,joyMenuMap,5);memcpy(oldR,joyRelayMap,5);memcpy(joyMenuMap,m,5);memcpy(joyRelayMap,r,5);portEXIT_CRITICAL(&joyConfigMux);
    if(!saveJoystickProfiles()){portENTER_CRITICAL(&joyConfigMux);memcpy(joyMenuMap,oldM,5);memcpy(joyRelayMap,oldR,5);portEXIT_CRITICAL(&joyConfigMux);webServer.send(500,"application/json","{\"ok\":false}");return;}
    webServer.send(200,"application/json","{\"ok\":true}");return;
  }
  String j="{\"menu\":[";
  for(int i=0;i<5;i++){if(i)j+=',';j+=(char)34;j+=joyMenuActionNames[joyMenuMap[i]];j+=(char)34;}
  j+="],\"relay\":[";
  for(int i=0;i<5;i++){if(i)j+=',';j+=(char)34;j+=joyRelayActionNames[joyRelayMap[i]];j+=(char)34;}
  j+="]}";
  webServer.sendHeader("Cache-Control","no-store");webServer.send(200,"application/json; charset=utf-8",j);
}

// ==================== TFT MUSIC UI / JOYSTICK ====================
int musicUiSelection = 0;
uint32_t musicUiLastDraw = 0;
uint32_t joyButtonDownAt = 0;
uint32_t joySwitchTransitionSinceMs = 0;
bool joyButtonHandled = false;
uint32_t lastRtcRefresh = 0;
bool musicUiRedrawPending = true;
bool musicUiHomePending = false;
bool relayTftPage=false;
enum PhysicalMenuPage : uint8_t { MENU_CLOSED, MENU_HOME, MENU_DISPLAY, MENU_ALARMS, MENU_CONNECTION, MENU_PROGRAMS, MENU_CONFIRM };
static PhysicalMenuPage physicalMenuPage = MENU_CLOSED;
static int physicalMenuSelection = 0;
static int physicalAlarmOffset = 0;
static uint32_t marqueeLastMs = 0;
static int marqueeOffsetPx = 0;
static String marqueeTrackCache = "";
static bool tftScreenBlanked = false;

uint8_t relayTftSelection=0;
uint8_t joyClickCount=0;
uint32_t joyLastClickMs=0;
const uint32_t JOY_CLICK_WINDOW_MS=900;
const uint32_t JOY_SINGLE_CLICK_DELAY_MS=250;
const uint32_t JOY_SWITCH_DEBOUNCE_MS=35;
uint32_t joyFirstClickMs=0;

// TFT layout is derived from the actual width and height after rotation.
static String tftCachedTrack="";
static int tftCachedMarqueeOffset=-1;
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
  int headerX=max(0,x-50);int headerW=min((int)tft.width()-headerX,w+100);tft.fillRect(headerX,0,headerW,28,deviceHeader565);tft.setTextColor(deviceBrandText565,deviceHeader565);tft.setTextSize(2);{const char* h="PADHANIS AUDIO";int tw=tft.textWidth(h);tft.setCursor(headerX+(headerW-tw)/2,6);tft.print(h);}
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
  tft.setTextColor(TFT_DARKGREY,TFT_BLACK);tft.setCursor(x+7,TFT_UI_H-14);tft.print("UP/DOWN: TRACK  LEFT/RIGHT: VOL");
  tftMusicFrameReady=true;tftCachedTrack="\x01";tftCachedMarqueeOffset=-2;tftCachedStatus=-1;tftCachedVolume=-1;tftCachedTrackNo=-1;tftCachedProgress=-1;tftCachedVolumePixels=-1;tftCachedSecond=0xFFFFFFFFUL;tftCachedDurationSecond=0xFFFFFFFFUL;
}

void drawMusicTftScreen(bool force=false){
  const uint32_t now=millis();const int x=TFT_UI_X,w=TFT_UI_W;
  if(!force&&tftMusicFrameReady&&now-musicUiLastDraw<50)return;musicUiLastDraw=now;
  if(force||!tftMusicFrameReady)drawMusicStaticFrame();
  String title=getFileName(currentTrack);
  if(title.endsWith(".mp3")||title.endsWith(".MP3"))title.remove(title.length()-4);
  if(!title.length())title="No track selected";
  const int titleBoxX=x+42,titleBoxY=43,titleBoxW=max(8,w-52),titleBoxH=37;
  if(title!=marqueeTrackCache){marqueeTrackCache=title;marqueeOffsetPx=0;marqueeLastMs=now;tftCachedMarqueeOffset=-2;tftCachedTrack="\x01";}
  tft.setTextColor(TFT_WHITE,TFT_BLACK);tft.setTextSize(2);tft.setTextDatum(TL_DATUM);
  const int titleWidth=tft.textWidth(title);const bool longTitle=titleWidth>titleBoxW-6;bool marqueeTick=false;
  if(longTitle&&now-marqueeLastMs>=90){marqueeLastMs=now;marqueeOffsetPx+=2;if(marqueeOffsetPx>titleWidth+30)marqueeOffsetPx=0;marqueeTick=true;}
  const bool titleNeedsDraw=(title!=tftCachedTrack||tftCachedMarqueeOffset==-2||(!longTitle&&tftCachedMarqueeOffset!=-1)||(longTitle&&(marqueeTick||tftCachedMarqueeOffset!=marqueeOffsetPx)));
  if(titleNeedsDraw){
    tft.fillRect(titleBoxX,titleBoxY,titleBoxW,titleBoxH,TFT_BLACK);
    if(!longTitle){tft.drawString(title,titleBoxX+(titleBoxW-titleWidth)/2,titleBoxY+10);tftCachedMarqueeOffset=-1;}
    else{
      // TFT_eSPI viewport coordinates are local to the viewport origin.
      tft.setViewport(titleBoxX,titleBoxY,titleBoxW,titleBoxH,true);
      tft.drawString(title,-marqueeOffsetPx,10);
      tft.drawString(title,-marqueeOffsetPx+titleWidth+30,10);
      tft.resetViewport();
      tftCachedMarqueeOffset=marqueeOffsetPx;
    }
    tftCachedTrack=title;
  }
  int status=playing&&!paused?1:paused?2:0;
  if(status!=tftCachedStatus){tft.fillRect(x+7,91,88,15,TFT_BLACK);tft.setTextSize(1);tft.setCursor(x+8,94);tft.setTextColor(status==1?TFT_GREEN:status==2?TFT_YELLOW:TFT_LIGHTGREY,TFT_BLACK);tft.print(status==1?"PLAYING":status==2?"PAUSED":"STOPPED");
    int cy=124,cx=x+w/2+24;tft.fillRect(cx-10,cy-10,20,20,TFT_BLACK);tft.setTextColor(TFT_WHITE,TFT_BLACK);tft.setTextSize(2);tft.setCursor(cx-5,116);tft.print(status==1?"||":">");tftCachedStatus=status;}
  int volumePct=(int)round(volumeGain*50.0f);if(volumePct!=tftCachedVolume){tft.fillRect(x+w-60,91,55,15,TFT_BLACK);tft.setTextSize(1);tft.setTextColor(TFT_WHITE,TFT_BLACK);tft.setCursor(x+w-62,94);tft.print("VOL ");tft.print(volumePct);tft.print('%');tftCachedVolume=volumePct;}
  int trackNo=currentIndex>=0?currentIndex+1:0;if(trackNo!=tftCachedTrackNo){tft.fillRect(x+43,203,90,15,TFT_BLACK);tft.setTextColor(TFT_CYAN,TFT_BLACK);tft.setTextSize(1);tft.setCursor(x+43,207);tft.print(trackNo);tft.print(" / ");tft.print(playlistCount);tftCachedTrackNo=trackNo;}
  uint32_t pos=tftCurrentPosition(now),dur=trackDurationMs;int innerW=w-18;int progressPx=dur?constrain((int)((uint64_t)pos*innerW/dur),0,innerW):0;
  if(tftCachedProgress<0){if(progressPx>0)tft.fillRect(x+9,154,progressPx,6,TFT_CYAN);tftCachedProgress=progressPx;}
  else if(progressPx>tftCachedProgress)tft.fillRect(x+9+tftCachedProgress,154,progressPx-tftCachedProgress,6,TFT_CYAN);
  else if(progressPx<tftCachedProgress)tft.fillRect(x+9+progressPx,154,tftCachedProgress-progressPx,6,TFT_BLACK);
  tftCachedProgress=progressPx;
  uint32_t sec=pos/1000,durSec=dur/1000;if(sec!=tftCachedSecond||durSec!=tftCachedDurationSecond){tft.fillRect(x+7,164,52,13,TFT_BLACK);tft.fillRect(x+w-52,164,48,13,TFT_BLACK);tft.setTextSize(1);tft.setTextColor(TFT_LIGHTGREY,TFT_BLACK);tft.setCursor(x+8,166);tft.print(tftFormatTime(pos));tft.setCursor(x+w-48,166);tft.print(tftFormatTime(dur));tftCachedSecond=sec;tftCachedDurationSecond=durSec;}
  int maxVolW=w-74;int volumePx=constrain((int)round(volumeGain/2.0f*maxVolW),0,maxVolW);
  if(volumePx!=tftCachedVolumePixels){
    const uint16_t volumeColor=volumeGain>1.75f?padhanisSwap565(tft.color565(235,65,65)):(volumeGain>=1.50f?padhanisSwap565(tft.color565(245,155,35)):TFT_GREEN);
    tft.fillRect(x+61,185,maxVolW,7,TFT_BLACK);
    if(volumePx>0)tft.fillRect(x+61,185,volumePx,7,volumeColor);
    tftCachedVolumePixels=volumePx;
  }
}

static void drawRelayCell(uint8_t i,uint8_t active){
  int cols=4; int gap=4; int margin=2;
   int cw=(TFT_UI_W-2*margin-(cols-1)*gap)/cols, ch=max(55,(TFT_UI_H-78)/2);
   int col=i%4,row=i/4,x=TFT_UI_X+margin+col*(cw+gap),y=38+row*(ch+6);
  bool on=(active&(1U<<i))!=0,sel=(relayTftSelection==i);uint16_t bg=on?TFT_DARKGREEN:padhanisSwap565(0x4208);uint16_t edge=sel?TFT_YELLOW:on?TFT_GREEN:TFT_DARKGREY;
  tft.fillRoundRect(x,y,cw,ch,7,bg);tft.drawRoundRect(x,y,cw,ch,7,edge);
  tft.setTextColor(on?TFT_WHITE:TFT_LIGHTGREY,bg);tft.setTextSize(1);String n=relayNames[i];
  for(int line=0;line<4;line++){int start=line*8;if(start>=n.length())break;String part=n.substring(start,min((int)n.length(),start+8));int tw=tft.textWidth(part);tft.setCursor(x+(cw-tw)/2,y+5+line*9);tft.print(part);}
  tft.setTextSize(2);tft.setCursor(x+cw/2-10,y+53);tft.print(on?"ON":"OFF");
  tftCachedRelayState[i]=on?1:0;tftCachedRelayNames[i]=relayNames[i];
}
void drawRelayTftScreen(bool force=false){
  uint32_t now=millis();if(!force&&tftRelayFrameReady&&now-musicUiLastDraw<50)return;musicUiLastDraw=now;
  uint8_t active=(uint8_t)relayEffectiveMask;
  if(force||!tftRelayFrameReady){tft.fillScreen(TFT_BLACK);int headerX=max(0,TFT_UI_X-55),headerW=min((int)tft.width()-headerX,TFT_UI_W+85);tft.fillRect(headerX,0,headerW,28,deviceHeader565);tft.setTextColor(deviceBrandText565,deviceHeader565);tft.setTextSize(2);{const char* h="RELAYS";int tw=tft.textWidth(h);int titleX=headerX+(headerW-tw)/2;tft.setCursor(titleX,6);tft.print(h);}tft.setTextSize(1);tft.setTextColor(TFT_CYAN,TFT_BLACK);tft.setCursor(TFT_UI_X+5,TFT_UI_H-12);tft.print("ARROWS: SELECT  CLICK: TOGGLE");tftRelayFrameReady=true;tftCachedRelaySelection=-1;for(int i=0;i<8;i++){tftCachedRelayState[i]=-1;tftCachedRelayNames[i]="";}}
  for(uint8_t i=0;i<8;i++){bool state=(active&(1U<<i))!=0;bool oldSelected=(tftCachedRelaySelection==(int)i),newSelected=(relayTftSelection==(int)i);if(tftCachedRelayState[i]!=(state?1:0)||tftCachedRelayNames[i]!=relayNames[i]||oldSelected!=newSelected)drawRelayCell(i,active);}
  tftCachedRelaySelection=relayTftSelection;
}
static void drawPhysicalHeader(const char* title) {
  tft.fillScreen(TFT_BLACK);
  tft.fillRoundRect(TFT_UI_X, 3, TFT_UI_W, 27, 5, deviceHeader565);
  tft.setTextColor(deviceBrandText565, deviceHeader565); tft.setTextSize(2);
  int tw=tft.textWidth(title); tft.setCursor(TFT_UI_X+(TFT_UI_W-tw)/2, 9); tft.print(title);
}

static bool performFactoryReset(){
  bool sdLocked=false;
  if(sdReady&&sdMutex){if(xSemaphoreTake(sdMutex,pdMS_TO_TICKS(2500))!=pdTRUE)return false;sdLocked=true;}
  bool alarmLocked=false;
  if(alarmMutex){if(xSemaphoreTake(alarmMutex,pdMS_TO_TICKS(1200))!=pdTRUE){if(sdLocked)xSemaphoreGive(sdMutex);return false;}alarmLocked=true;}
  if(sdReady){const char* files[]={"/eq.cfg","/relay_names.cfg","/relay_names.tmp","/relay_names.bak",ALARM_DATA_PATH,ALARM_TEMP_PATH,ALARM_BACKUP_PATH};for(const char* f:files)if(SD.exists(f))SD.remove(f);}
  alarmCount=0;nextAlarmId=1;lastSchedulerMinute="";alarmPlaybackActive=false;alarmRepeatsRemaining=0;activeAlarmId=0;
  if(alarmLocked)xSemaphoreGive(alarmMutex);
  if(sdLocked)xSemaphoreGive(sdMutex);

  Preferences resetPrefs;
  const char* spaces[]={"padhanis","padh-miui","tft-colors","joysens"};
  for(const char* ns:spaces){if(resetPrefs.begin(ns,false)){resetPrefs.clear();resetPrefs.end();}}

  displayAlwaysOn=false;displayTimeoutMinutes=5;displayBrightness=180;backGestureClicks=3;physicalBackDirection=0;
  const uint32_t defaultText[7]={0x5D4D2E,0x5D4D2E,0x5D4D2E,0x5D4D2E,0x5D4D2E,0x5D4D2E,0x5D4D2E};
  const uint32_t defaultBars[7]={0xEEE9DC,0xEEE9DC,0xEEE9DC,0xEEE9DC,0xEEE9DC,0xEEE9DC,0xEEE9DC};
  memcpy(webSectionTextColor,defaultText,sizeof(defaultText));memcpy(webSectionBarColor,defaultBars,sizeof(defaultBars));
  deviceHeaderRgb=0x008B8B;deviceBrandTextRgb=0xFFFFFF;applyDeviceTftColors();
  joyActionMap[0]=3;joyActionMap[1]=2;joyActionMap[2]=0;joyActionMap[3]=1;joyActionMap[4]=4;
  setDefaultJoyThresholds();for(int i=0;i<4;i++)joyDirectionEnabled[i]=true;
  joyDebounceMs=75;joyNeutralStableMs=100;joyRepeatMs=110;joyThresholdsLoaded=true;
  eqBass=eqMid=eqTreble=requestedBass=requestedMid=requestedTreble=0.0f;eqEnabled=true;eqChangePending=true;
  relayNames[0]="رله ۱";relayNames[1]="رله ۲";relayNames[2]="رله ۳";relayNames[3]="رله ۴";relayNames[4]="رله ۵";relayNames[5]="رله ۶";relayNames[6]="رله ۷";relayNames[7]="رله ۸";
  manualRelayMask=0;manualRelayOverrideMask=0;relayEffectiveMask=0;saveManualRelayState();RelayWire.beginTransmission(RELAY_PCF_ADDRESS);RelayWire.write((uint8_t)0xFF);RelayWire.endTransmission();lastRelayOutput=0xFF;relayOutputKnown=true;
  playMode=MODE_ONCE;highVolumeConfirmed=false;requestVolume(0.25f);
  applyTftBrightness();
  factoryResetPending=false;factoryResetGeneration++;
  physicalConfirmKind=0;physicalMenuPage=MENU_CLOSED;physicalMenuFrameReady=false;
  tftMusicFrameReady=false;tftRelayFrameReady=false;musicUiRedrawPending=true;
  Serial.println("[RESET] Factory defaults restored; music files retained, alarm schedules cleared");
  return true;
}
static void drawPhysicalMenuRow(int row) {
  tft.setTextSize(1);
  if(physicalMenuPage==MENU_HOME) {
    if(row<0||row>=5)return;
    const char* opts[]={"Display settings","Check alarms","Connection info","Programs list","BACK"};
    int y=35+row*40;uint16_t bg=row==physicalMenuSelection?TFT_DARKCYAN:TFT_BLACK;
    tft.fillRoundRect(TFT_UI_X+5,y,TFT_UI_W-10,37,5,bg);
    tft.drawRoundRect(TFT_UI_X+5,y,TFT_UI_W-10,37,5,row==physicalMenuSelection?TFT_YELLOW:TFT_DARKGREY);
    tft.setTextSize(2);tft.setTextColor(TFT_WHITE,bg);tft.setCursor(TFT_UI_X+12,y+10);tft.print(opts[row]);
    tft.setTextSize(1);
  } else if(physicalMenuPage==MENU_DISPLAY) {
    if(row<0||row>=4)return;
    const char* labels[]={"Brightness","Always On","Auto off (min)","BACK"};
    int y=43+row*43;uint16_t bg=row==physicalMenuSelection?TFT_DARKCYAN:TFT_BLACK;
    tft.fillRoundRect(TFT_UI_X+5,y,TFT_UI_W-10,36,5,bg);
    tft.drawRoundRect(TFT_UI_X+5,y,TFT_UI_W-10,36,5,row==physicalMenuSelection?TFT_YELLOW:TFT_DARKGREY);
    tft.setTextColor(TFT_WHITE,bg);tft.setCursor(TFT_UI_X+12,y+8);tft.print(labels[row]);
    tft.setCursor(TFT_UI_X+TFT_UI_W-82,y+8);if(row==physicalMenuSelection&&physicalMenuEditing){tft.setTextColor(TFT_YELLOW,bg);tft.print("EDIT ");tft.setTextColor(TFT_WHITE,bg);}
    if(row==0){if(tftBrightnessSupported)tft.print(displayBrightness);else tft.print("N/A");}
    if(row==1)tft.print(displayAlwaysOn?"ON":"OFF");
    if(row==2){tft.print(displayTimeoutMinutes);tft.print("m");}
    if(row==0&&tftBrightnessSupported){
      int bx=TFT_UI_X+12,by=y+25,bw=TFT_UI_W-24;
      tft.drawRoundRect(bx,by,bw,6,2,TFT_DARKGREY);
      int fill=(bw-2)*(int)displayBrightness/255;
      if(fill>0)tft.fillRoundRect(bx+1,by+1,fill,4,1,TFT_CYAN);
    }
  } else if(physicalMenuPage==MENU_ALARMS) {
    if(row<0||row>=4||alarmCount<=0)return;
    int idx=physicalAlarmOffset+row,y=43+row*43;
    if(idx>=alarmCount){tft.fillRect(TFT_UI_X+3,y,TFT_UI_W-6,37,TFT_BLACK);return;}
    uint16_t bg=row==physicalMenuSelection?TFT_DARKCYAN:TFT_BLACK;
    tft.fillRoundRect(TFT_UI_X+4,y,TFT_UI_W-8,35,5,bg);
    tft.drawRoundRect(TFT_UI_X+4,y,TFT_UI_W-8,35,5,row==physicalMenuSelection?TFT_YELLOW:TFT_DARKGREY);
    tft.setTextColor(TFT_WHITE,bg);tft.setCursor(TFT_UI_X+10,y+6);
    String nm=alarms[idx].name;if(nm.length()>17)nm=nm.substring(0,17);tft.print(nm);
    tft.setCursor(TFT_UI_X+10,y+21);tft.print(alarms[idx].time);
    tft.setCursor(TFT_UI_X+TFT_UI_W-48,y+13);tft.print(alarms[idx].enabled?"ON":"OFF");
  } else if(physicalMenuPage==MENU_PROGRAMS) {
    if(row<0||row>=5)return;
    int idx=physicalMenuSelection-2+row,y=40+row*34;
    tft.fillRect(TFT_UI_X+3,y,TFT_UI_W-6,31,TFT_BLACK);
    if(idx<0||idx>=playlistCount)return;
    uint16_t bg=idx==physicalMenuSelection?TFT_DARKCYAN:TFT_BLACK;
    tft.fillRoundRect(TFT_UI_X+4,y,TFT_UI_W-8,29,4,bg);
    tft.setTextSize(2);tft.setTextColor(TFT_WHITE,bg);
    String nm=getFileName(playlist[idx]);
    String prefix=String(idx+1)+". ";
    const int maxTextW=TFT_UI_W-26;
    while(nm.length()>1 && tft.textWidth(prefix+nm)>maxTextW) nm.remove(nm.length()-1);
    tft.setCursor(TFT_UI_X+9,y+6);tft.print(prefix);tft.print(nm);
    tft.setTextSize(1);
  }
}
static void drawPhysicalMenu(bool force=false) {
  static int lastPage=-1,lastSelection=-1,lastOffset=-1;
  bool pageChanged=force||!physicalMenuFrameReady||lastPage!=(int)physicalMenuPage;
  if(pageChanged) {
    drawPhysicalHeader(physicalMenuPage==MENU_CONFIRM?"CONFIRM ACTION":physicalMenuPage==MENU_HOME?"PADHANIS MENU":
      physicalMenuPage==MENU_DISPLAY?"DISPLAY SETTINGS":
      physicalMenuPage==MENU_ALARMS?"ALARMS":physicalMenuPage==MENU_PROGRAMS?"PROGRAMS":"CONNECTION");
    tft.setTextSize(1);
    if(physicalMenuPage==MENU_HOME) {
      for(int i=0;i<5;i++)drawPhysicalMenuRow(i);
    } else if(physicalMenuPage==MENU_DISPLAY) {
      for(int i=0;i<4;i++)drawPhysicalMenuRow(i);
      tft.setTextColor(TFT_LIGHTGREY,TFT_BLACK);tft.setCursor(TFT_UI_X+7,TFT_UI_H-13);tft.print(physicalMenuEditing?"UP/DOWN: ADJUST  CLICK: DONE":"UP/DOWN: SELECT  CLICK: EDIT");
    } else if(physicalMenuPage==MENU_ALARMS) {
      if(alarmCount==0){tft.setTextColor(TFT_LIGHTGREY,TFT_BLACK);tft.setCursor(TFT_UI_X+10,55);tft.print("No alarms configured");}
      for(int i=0;i<4;i++)drawPhysicalMenuRow(i);
      tft.setTextColor(TFT_LIGHTGREY,TFT_BLACK);tft.setCursor(TFT_UI_X+5,TFT_UI_H-13);tft.print("CLICK: TOGGLE  BACK: MENU");
    } else if(physicalMenuPage==MENU_PROGRAMS) {
      if(playlistCount<=0){tft.setTextColor(TFT_LIGHTGREY,TFT_BLACK);tft.setCursor(TFT_UI_X+10,55);tft.print("No tracks available");}
      for(int i=0;i<5;i++)drawPhysicalMenuRow(i);
    } else if(physicalMenuPage==MENU_CONFIRM) {
      tft.setTextColor(TFT_WHITE,TFT_BLACK);tft.setTextSize(1);
      if(physicalConfirmKind==3){tft.setCursor(TFT_UI_X+8,50);tft.print("Make device PUBLIC?");tft.setCursor(TFT_UI_X+8,70);tft.print("Admins and MAC lists erased.");tft.setCursor(TFT_UI_X+8,90);tft.print("Wi-Fi credentials are kept.");}
      else if(physicalConfirmKind==2){tft.setCursor(TFT_UI_X+8,58);tft.print("Factory reset requested");tft.setCursor(TFT_UI_X+8,78);tft.print("Settings and alarm schedules reset.");tft.setCursor(TFT_UI_X+8,98);tft.print("Music files will be kept.");}
      else {tft.setCursor(TFT_UI_X+8,58);tft.print("Volume above 175% can damage");tft.setCursor(TFT_UI_X+8,76);tft.print("the speaker. Continue carefully.");}
      const int by=145,bw=92,bh=34,gap=12,left=TFT_UI_X+(TFT_UI_W-(bw*2+gap))/2;
      uint16_t yesBg=physicalMenuSelection==0?TFT_DARKGREEN:TFT_DARKGREY;
      uint16_t noBg=physicalMenuSelection==1?TFT_DARKCYAN:TFT_DARKGREY;
      tft.fillRoundRect(left,by,bw,bh,5,yesBg);tft.drawRoundRect(left,by,bw,bh,5,physicalMenuSelection==0?TFT_YELLOW:TFT_LIGHTGREY);
      tft.fillRoundRect(left+bw+gap,by,bw,bh,5,noBg);tft.drawRoundRect(left+bw+gap,by,bw,bh,5,physicalMenuSelection==1?TFT_YELLOW:TFT_LIGHTGREY);
      tft.setTextColor(TFT_WHITE,yesBg);tft.setCursor(left+34,by+13);tft.print("YES");
      tft.setTextColor(TFT_WHITE,noBg);tft.setCursor(left+bw+gap+34,by+13);tft.print("NO");
      tft.setTextColor(TFT_LIGHTGREY,TFT_BLACK);tft.setCursor(TFT_UI_X+8,TFT_UI_H-25);tft.print("ARROWS: SELECT   CLICK: CONFIRM");
    } else {
      tft.setTextColor(TFT_WHITE,TFT_BLACK);tft.setCursor(TFT_UI_X+8,48);tft.print("Wi-Fi: ");tft.println(wifiSsid);
      tft.setCursor(TFT_UI_X+8,70);tft.print("Password: ");tft.println(wifiPassword);
      tft.setCursor(TFT_UI_X+8,92);tft.print("AP: ");tft.println(WiFi.getMode()==WIFI_AP?"ON":"OFF");
      tft.setCursor(TFT_UI_X+8,110);tft.print("IP: ");
      if(WiFi.getMode()==WIFI_AP && WiFi.softAPIP()!=IPAddress(0,0,0,0))tft.println(WiFi.softAPIP());else tft.println("Unavailable");
      tft.setCursor(TFT_UI_X+8,132);tft.print("Web: http://");tft.println(WiFi.softAPIP());
      tft.setTextColor(TFT_YELLOW,TFT_BLACK);tft.setCursor(TFT_UI_X+8,160);tft.print("QR: offline encoder unavailable");
      tft.setTextColor(TFT_LIGHTGREY,TFT_BLACK);tft.setCursor(TFT_UI_X+8,TFT_UI_H-13);tft.print("BACK: MENU");
    }
    if(physicalMenuPage!=MENU_CONFIRM){tft.setTextColor(TFT_LIGHTGREY,TFT_BLACK);tft.setCursor(TFT_UI_X+5,TFT_UI_H-25);tft.print("3 clicks: BACK");}
    physicalMenuFrameReady=true;lastPage=(int)physicalMenuPage;lastSelection=physicalMenuSelection;lastOffset=physicalAlarmOffset;
    return;
  }
  if(physicalMenuPage==MENU_ALARMS&&lastOffset!=physicalAlarmOffset) {
    for(int i=0;i<4;i++)drawPhysicalMenuRow(i);
  } else if(physicalMenuPage==MENU_PROGRAMS&&lastSelection!=physicalMenuSelection) {
    for(int i=0;i<5;i++)drawPhysicalMenuRow(i);
  } else if(lastSelection!=physicalMenuSelection) {
    drawPhysicalMenuRow(lastSelection);drawPhysicalMenuRow(physicalMenuSelection);
  } else if(physicalMenuPage==MENU_HOME||physicalMenuPage==MENU_DISPLAY||physicalMenuPage==MENU_ALARMS||physicalMenuPage==MENU_PROGRAMS) {
    // A pending update without navigation (e.g. alarm toggle or brightness change)
    // redraws only the active row.
    const int row=(physicalMenuPage==MENU_PROGRAMS)?2:physicalMenuSelection;
    drawPhysicalMenuRow(row);
  }
  lastPage=(int)physicalMenuPage;lastSelection=physicalMenuSelection;lastOffset=physicalAlarmOffset;
}
static void enterPhysicalMenu(){physicalMenuEditing=false;physicalMenuPage=MENU_HOME;physicalMenuSelection=0;physicalMenuFrameReady=false;tftMusicFrameReady=false;tftRelayFrameReady=false;musicUiRedrawPending=true;}
static void leavePhysicalMenu(){physicalMenuEditing=false;if(physicalConfirmKind){if(physicalConfirmKind==2)factoryResetPending=false;physicalConfirmKind=0;}physicalMenuPage=MENU_CLOSED;physicalMenuFrameReady=false;musicUiRedrawPending=true;tftMusicFrameReady=false;tftRelayFrameReady=false;}
static void startPhysicalConfirmation(uint8_t kind,float gain){physicalConfirmKind=kind;physicalConfirmVolume=gain;physicalConfirmStartedMs=millis();physicalMenuPage=MENU_CONFIRM;physicalMenuSelection=1;physicalMenuFrameReady=false;tftMusicFrameReady=false;tftRelayFrameReady=false;musicUiRedrawPending=true;}
static void cancelPhysicalConfirmation(){if(physicalConfirmKind==2)factoryResetPending=false;if(physicalConfirmKind==3){publicResetRequested=false;secLog("PUBLIC_RESET_TIMEOUT");}physicalConfirmKind=0;physicalMenuPage=MENU_CLOSED;physicalMenuFrameReady=false;tftMusicFrameReady=false;tftRelayFrameReady=false;musicUiRedrawPending=true;}
static void physicalMenuMove(int dir){
  if(physicalMenuPage==MENU_DISPLAY&&physicalMenuEditing){physicalMenuChange(dir);return;}
  if(physicalMenuPage==MENU_CONFIRM){physicalMenuSelection=physicalMenuSelection?0:1;physicalMenuFrameReady=false;}
  else if(physicalMenuPage==MENU_HOME){physicalMenuSelection=(physicalMenuSelection+(dir==2?4:1))%5;}
  else if(physicalMenuPage==MENU_DISPLAY){physicalMenuSelection=(physicalMenuSelection+(dir==2?3:1))%4;}
  else if(physicalMenuPage==MENU_PROGRAMS){if(playlistCount>0){if(dir==2){if(physicalMenuSelection>0)physicalMenuSelection--;}else if(physicalMenuSelection+1<playlistCount)physicalMenuSelection++;}}
  else if(physicalMenuPage==MENU_ALARMS){
    if(alarmCount>0){if(dir==2){if(physicalMenuSelection>0)physicalMenuSelection--;else if(physicalAlarmOffset>0)physicalAlarmOffset--;}
      else {if(physicalMenuSelection<3&&physicalAlarmOffset+physicalMenuSelection+1<alarmCount)physicalMenuSelection++;else if(physicalAlarmOffset+4<alarmCount)physicalAlarmOffset++;}}
  }
  musicUiRedrawPending=true;
}
static void physicalMenuChange(int dir){
  if(physicalMenuPage==MENU_DISPLAY){
    if(physicalMenuSelection==0){if(tftBrightnessSupported){displayBrightness=(uint8_t)constrain((int)displayBrightness+(dir==3?16:-16),25,255);applyTftBrightness();}}
    else if(physicalMenuSelection==1)displayAlwaysOn=(dir==2);
    else if(physicalMenuSelection==2)displayTimeoutMinutes=(uint16_t)constrain((int)displayTimeoutMinutes+(dir==3?1:-1),1,240);
    musicUiRedrawPending=true;
  }
}
static void physicalMenuSelect(){
  if(physicalMenuPage==MENU_CONFIRM){
    const uint8_t kind=physicalConfirmKind;const float target=physicalConfirmVolume;const bool yes=(physicalMenuSelection==0);
    physicalConfirmKind=0;
    if(yes){
      if(kind==1){highVolumeConfirmed=true;requestPhysicalVolume(target);}
      else if(kind==2){if(!performFactoryReset()){factoryResetPending=false;Serial.println("[RESET] Factory reset failed; SD may be busy");}}
      else if(kind==3){adminCount=whiteCount=blackCount=employeeCount=0;whiteFilterEnabled=false;blackFilterEnabled=false;adminPassword="0000";adminSessionToken="";bool saved=saveSec();publicResetRequested=false;secLog(saved?"PUBLIC_RESET_CONFIRMED":"PUBLIC_RESET_SAVE_FAILED");}
    }else if(kind==2)factoryResetPending=false;
    else if(kind==3){publicResetRequested=false;secLog("PUBLIC_RESET_CANCELLED");}
    physicalMenuPage=MENU_CLOSED;physicalMenuFrameReady=false;tftMusicFrameReady=false;tftRelayFrameReady=false;musicUiRedrawPending=true;
  } else if(physicalMenuPage==MENU_HOME){
    if(physicalMenuSelection==0){physicalMenuEditing=false;physicalMenuPage=MENU_DISPLAY;physicalMenuSelection=0;}
    else if(physicalMenuSelection==1){physicalMenuPage=MENU_ALARMS;physicalMenuSelection=0;physicalAlarmOffset=0;}
    else if(physicalMenuSelection==2)physicalMenuPage=MENU_CONNECTION;
    else if(physicalMenuSelection==3){physicalMenuPage=MENU_PROGRAMS;physicalMenuSelection=max(0,currentIndex);}
    else leavePhysicalMenu();
  } else if(physicalMenuPage==MENU_PROGRAMS){
    if(physicalMenuSelection>=0&&physicalMenuSelection<playlistCount){AudioCommand c={};c.type=AC_PLAY_INDEX;c.value=physicalMenuSelection;queueAudioCommand(c);leavePhysicalMenu();}
  } else if(physicalMenuPage==MENU_DISPLAY){
    if(physicalMenuSelection==3){saveDisplaySettings();physicalMenuEditing=false;physicalMenuPage=MENU_HOME;}
    else {physicalMenuEditing=!physicalMenuEditing;if(!physicalMenuEditing)saveDisplaySettings();}
  } else if(physicalMenuPage==MENU_ALARMS){
    int idx=physicalAlarmOffset+physicalMenuSelection;
    if(idx>=0&&idx<alarmCount){
      bool sdTaken=false,alarmTaken=false;
      if(sdMutex){sdTaken=(xSemaphoreTake(sdMutex,0)==pdTRUE);if(!sdTaken){Serial.println("[JOY] SD busy; alarm toggle skipped");return;}}
      if(alarmMutex){alarmTaken=(xSemaphoreTake(alarmMutex,0)==pdTRUE);if(!alarmTaken){if(sdTaken)xSemaphoreGive(sdMutex);return;}}
      bool old=alarms[idx].enabled;alarms[idx].enabled=!old;
      if(!saveAlarmsToSD())alarms[idx].enabled=old;
      if(alarmTaken)xSemaphoreGive(alarmMutex);
      if(sdTaken)xSemaphoreGive(sdMutex);
    }
  }
  musicUiRedrawPending=true;
}

void serviceTftUi(){
  serviceTftPower();
  if(physicalConfirmKind && millis()-physicalConfirmStartedMs>60000UL){cancelPhysicalConfirmation();Serial.println("[CONFIRM] Physical confirmation timed out");}
  if(tftIsSleeping)return;
  if(physicalMenuPage!=MENU_CLOSED){if(musicUiRedrawPending){drawPhysicalMenu();musicUiRedrawPending=false;}return;}
  if(relayTftPage){if(!tftRelayFrameReady||musicUiRedrawPending)drawRelayTftScreen(!tftRelayFrameReady);else drawRelayTftScreen(false);}
  else{if(!tftMusicFrameReady||musicUiRedrawPending)drawMusicTftScreen(!tftMusicFrameReady);else drawMusicTftScreen(false);}
  musicUiRedrawPending=false;
}

void initializeAudioSubsystem(){
  Wire.begin(RTC_SDA,RTC_SCL);rtcAvailable=rtc.begin();
  if(rtcAvailable){DateTime rt=rtc.now();if(rt.isValid()&&rt.year()>=2024&&rt.year()<=2099&&!rtc.lostPower()){setSystemClockFromDateTime(rt);clockValid=true;Serial.printf("[RTC] DS3231 detected; %04d-%02d-%02d %02d:%02d:%02d\\n",rt.year(),rt.month(),rt.day(),rt.hour(),rt.minute(),rt.second());}else{clockValid=false;Serial.println("[RTC] Detected but clock invalid/lost power; set it from web panel");}}
  else{clockValid=false;Serial.println("[RTC] DS3231 not detected; automatic reconnect enabled");}
  Preferences volumePrefs;
  if(volumePrefs.begin("padhvol",true)){
    volumeGain=constrain((float)volumePrefs.getUShort("master",25)/100.0f,0.0f,2.0f);
    volumePrefs.end();
  }
  portENTER_CRITICAL(&volumeTargetMux);joystickVolumeTarget=volumeGain;portEXIT_CRITICAL(&volumeTargetMux);
  Serial.printf("[AUDIO] Restored master volume: %d%%\\n",(int)lroundf(volumeGain*100.0f));
  if(!sdReady)Serial.println("[AUDIO] SD unavailable; player disabled");else{loadAlarmsFromSD();loadEQSettings();}loadJoystickConfig();loadJoystickProfiles();
#if JOY_ENABLED
  pinMode(JOY_SW_PIN,INPUT_PULLUP);analogReadResolution(12);delay(60);uint32_t sx=0,sy=0;for(int i=0;i<24;i++){sx+=analogRead(JOY_X_PIN);sy+=analogRead(JOY_Y_PIN);delay(2);}joyCenterX=sx/24;joyCenterY=sy/24;loadJoyThresholdSettings();Serial.printf("[JOY] Calibrated X=%d Y=%d\n",joyCenterX,joyCenterY);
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
    case 2:case 3:{float target;portENTER_CRITICAL(&volumeTargetMux);target=constrain(joystickVolumeTarget+(action==3?0.02f:-0.02f),0.0f,2.0f);portEXIT_CRITICAL(&volumeTargetMux);requestPhysicalVolume(target);return;}
    case 4:c.type=AC_TOGGLE;break;case 5:c.type=AC_STOP;break;case 6:return;case 7:if(relayTftPage){relayTftPage=false;tftRelayFrameReady=false;tftMusicFrameReady=false;musicUiRedrawPending=true;}return;default:return;
  }
  if(!queueAudioCommand(c))Serial.println("[JOY] Audio command queue full");
}
static void loadManualRelayState(){
  Preferences p;
  if(!p.begin("padhrel",true))return;
  manualRelayMask=p.getUChar("manual",0);
  manualRelayOverrideMask=p.getUChar("override",0);
  p.end();
  Serial.printf("[RELAY] Restored manual state: mask=0x%02X override=0x%02X\\n",(unsigned)manualRelayMask,(unsigned)manualRelayOverrideMask);
}
static void saveManualRelayState(){
  Preferences p;
  if(!p.begin("padhrel",false)){Serial.println("[RELAY] Could not open NVS for manual-state save");return;}
  p.putUChar("manual",(uint8_t)manualRelayMask);
  p.putUChar("override",(uint8_t)manualRelayOverrideMask);
  p.end();
}
void queueRelayToggle(uint8_t idx){
  if(idx>=8)return;
  const uint8_t bit=(uint8_t)(1U<<idx);
  uint8_t members=bit;
  if(relayGroupId[idx])for(uint8_t i=0;i<8;i++)if(relayGroupId[i]==relayGroupId[idx])members|=(uint8_t)(1U<<i);
  uint8_t mask=(uint8_t)manualRelayMask;
  uint8_t over=(uint8_t)manualRelayOverrideMask;
  // If this relay was already manually overridden, toggle that pending manual
  // state. Otherwise start from the actual output state (including schedules).
  const bool state=(over&members)?((mask&members)==members):((relayEffectiveMask&members)==members);
  mask=state?(uint8_t)(mask&~members):(uint8_t)(mask|members);
  over=(uint8_t)(over|members);
  manualRelayMask=mask;
  manualRelayOverrideMask=over;
  saveManualRelayState();
  Serial.printf("[JOY] Relay %u toggle queued -> %s (manual=0x%02X override=0x%02X)\n",
                (unsigned)(idx+1),(mask&bit)?"ON":"OFF",(unsigned)mask,(unsigned)over);
}

void processJoystick(){
#if JOY_ENABLED
  const uint32_t now=millis();
  if(now-joyLastActionMs<JOY_SAMPLE_INTERVAL_MS)return;
  joyLastActionMs=now;
  uint16_t trigger[4],release[4],debounceMs,neutralMs,repeatMs;
  bool directionEnabled[4];uint8_t actionMap[5],menuMap[5],relayMap[5];
  portENTER_CRITICAL(&joyConfigMux);
  memcpy(trigger,joyTriggerRaw,sizeof(trigger));memcpy(release,joyReleaseRaw,sizeof(release));
  memcpy(directionEnabled,joyDirectionEnabled,sizeof(directionEnabled));memcpy(actionMap,joyActionMap,sizeof(actionMap));memcpy(menuMap,joyMenuMap,sizeof(menuMap));memcpy(relayMap,joyRelayMap,sizeof(relayMap));
  debounceMs=joyDebounceMs;neutralMs=joyNeutralStableMs;repeatMs=joyRepeatMs;
  portEXIT_CRITICAL(&joyConfigMux);

  // Read the switch first. While it is pressed (and for the release sample),
  // axis motion is ignored so a click cannot also trigger a direction.
  const bool swRawDown=(digitalRead(JOY_SW_PIN)==LOW);
  const bool switchBusy=swRawDown||joySwitchWasDown;

  if(!switchBusy) {
    int32_t sx=0,sy=0;
    for(int i=0;i<4;i++){sx+=analogRead(JOY_X_PIN);sy+=analogRead(JOY_Y_PIN);}
    const int x=sx/4,y=sy/4,dx=x-joyCenterX,dy=y-joyCenterY,ax=abs(dx),ay=abs(dy);
    int dir=0;
    const bool cand[4]={
      directionEnabled[0]&&y<=(int)trigger[0],
      directionEnabled[1]&&y>=(int)trigger[1],
      directionEnabled[2]&&x<=(int)trigger[2],
      directionEnabled[3]&&x>=(int)trigger[3]
    };
    int best=-1,bestDelta=-1;
    for(int k=0;k<4;k++)if(cand[k]){
      const int delta=(k<2?ay:ax);
      if(delta>bestDelta){best=k;bestDelta=delta;}
    }
    if(best==0)dir=2;else if(best==1)dir=3;else if(best==2)dir=-1;else if(best==3)dir=1;

    bool neutral=false;
    const bool anyDirectionActive=cand[0]||cand[1]||cand[2]||cand[3];
    if(joyLastDirection==2)neutral=(y>=(int)release[0])&&!cand[1]&&!cand[2]&&!cand[3];
    else if(joyLastDirection==3)neutral=(y<=(int)release[1])&&!cand[0]&&!cand[2]&&!cand[3];
    else if(joyLastDirection==-1)neutral=(x>=(int)release[2])&&!cand[0]&&!cand[1]&&!cand[3];
    else if(joyLastDirection==1)neutral=(x<=(int)release[3])&&!cand[0]&&!cand[1]&&!cand[2];
    else neutral=!anyDirectionActive&&(ax<=JOY_DEADZONE_X&&ay<=JOY_DEADZONE_Y);

    if(neutral){
      if(!joyNeutralSinceMs)joyNeutralSinceMs=now;
      if(now-joyNeutralSinceMs>=neutralMs){
        joyLastDirection=0;joyCandidateDirection=0;joyCandidateSinceMs=0;
      }
    } else joyNeutralSinceMs=0;

    // One detent per excursion: the direction is re-armed only after the
    // calibrated release threshold has been held for joyNeutralStableMs.
    if(dir&&joyLastDirection==0){
      if(dir!=joyCandidateDirection){joyCandidateDirection=dir;joyCandidateSinceMs=now;}
      else if(now-joyCandidateSinceMs>=debounceMs){
        wakeTftDisplay();lastValidJoystickActivityMs=now;
        joyLastDirection=dir;joyCandidateDirection=0;joyCandidateSinceMs=0;
        const int gi=(dir==2?0:dir==3?1:dir==-1?2:3);
        const uint8_t menuAction=menuMap[gi],relayAction=relayMap[gi];
        const bool menuBack=(physicalMenuPage!=MENU_CLOSED&&physicalMenuPage!=MENU_CONFIRM)&&
          (((physicalBackDirection==1&&dir==2)||(physicalBackDirection==2&&dir==3)||
            (physicalBackDirection==3&&dir==-1)||(physicalBackDirection==4&&dir==1))||menuAction==5);
        if(menuBack){
          if(physicalMenuPage==MENU_DISPLAY)saveDisplaySettings();
          if(physicalMenuPage==MENU_HOME)leavePhysicalMenu();
          else{physicalMenuPage=MENU_HOME;physicalMenuSelection=0;musicUiRedrawPending=true;}
        } else if(physicalMenuPage!=MENU_CLOSED){
          if(physicalMenuPage==MENU_CONFIRM){if(dir==2||dir==3)physicalMenuMove(dir);}
          else if(menuAction==0)physicalMenuMove(2);
          else if(menuAction==1)physicalMenuMove(3);
          else if(menuAction==2)physicalMenuChange(2);
          else if(menuAction==3)physicalMenuChange(3);
          else if(menuAction==4)physicalMenuSelect();
        } else if(relayTftPage){
          uint8_t row=relayTftSelection/4,col=relayTftSelection%4;
          if(relayAction==0)row=0;
          else if(relayAction==1)row=1;
          else if(relayAction==2)col=(col+3)%4;
          else if(relayAction==3)col=(col+1)%4;
          else if(relayAction==4)queueRelayToggle(relayTftSelection);
          else if(relayAction==5){relayTftPage=false;tftRelayFrameReady=false;tftMusicFrameReady=false;}
          relayTftSelection=(uint8_t)(row*4+col);
          musicUiRedrawPending=true;
        } else {
          const uint8_t action=actionMap[gi];
          selectJoystickAction(action);
          joyVolumeHoldSinceMs=(action==2||action==3)?now:0;
          joyVolumeRepeatMs=0;
          musicUiRedrawPending=true;
        }
      }
    } else if(!dir) {
      joyCandidateDirection=0;joyCandidateSinceMs=0;
    }

    if(physicalMenuPage==MENU_CLOSED&&!relayTftPage&&joyLastDirection&&!neutral){
      const int gi=joyLastDirection==2?0:joyLastDirection==3?1:joyLastDirection==-1?2:3;
      const uint8_t action=actionMap[gi];
      if(action==2||action==3){
        if(!joyVolumeHoldSinceMs){joyVolumeHoldSinceMs=now;joyVolumeRepeatMs=0;}
        if(now-joyVolumeHoldSinceMs>=JOY_VOLUME_HOLD_DELAY_MS&&
           (!joyVolumeRepeatMs||now-joyVolumeRepeatMs>=repeatMs)){
          float target;portENTER_CRITICAL(&volumeTargetMux);
          target=constrain(joystickVolumeTarget+(action==3?JOY_VOLUME_STEP:-JOY_VOLUME_STEP),0.0f,2.0f);
          portEXIT_CRITICAL(&volumeTargetMux);
          requestPhysicalVolume(target);
          joyVolumeRepeatMs=now;
        }
      }
    }
    if(!dir&&neutral){joyVolumeHoldSinceMs=0;joyVolumeRepeatMs=0;}
  }

  if(swRawDown!=joySwitchWasDown){
    if(!joySwitchTransitionSinceMs)joySwitchTransitionSinceMs=now;
    if(now-joySwitchTransitionSinceMs>=JOY_SWITCH_DEBOUNCE_MS){
      joySwitchWasDown=swRawDown;
      joySwitchTransitionSinceMs=0;
      if(swRawDown){
        wakeTftDisplay();joyButtonDownAt=now;joyButtonHandled=false;
        joyVolumeHoldSinceMs=0;joyVolumeRepeatMs=0;
      } else if(!joyButtonHandled&&now-joyButtonDownAt>=JOY_SWITCH_DEBOUNCE_MS){
        if(joyClickCount==0||now-joyFirstClickMs>JOY_CLICK_WINDOW_MS){
          joyClickCount=1;joyFirstClickMs=now;
        } else if(joyClickCount<4) joyClickCount++;
        joyLastClickMs=now;
      }
    }
  } else joySwitchTransitionSinceMs=0;

  if(!swRawDown&&!joySwitchWasDown&&joyClickCount&&now-joyLastClickMs>=JOY_SINGLE_CLICK_DELAY_MS){
    const uint8_t clicks=joyClickCount;
    const bool inWindow=(joyLastClickMs-joyFirstClickMs)<=JOY_CLICK_WINDOW_MS;
    joyClickCount=0;
    if(clicks>=4&&inWindow){
      if(physicalMenuPage!=MENU_CLOSED){leavePhysicalMenu();relayTftPage=true;}
      else relayTftPage=!relayTftPage;
      if(relayTftPage){relayTftSelection=0;tftRelayFrameReady=false;}
      else tftMusicFrameReady=false;
      musicUiRedrawPending=true;joyVolumeHoldSinceMs=0;joyVolumeRepeatMs=0;
    } else if(clicks==3){
      if(physicalMenuPage!=MENU_CLOSED)leavePhysicalMenu();
      else if(relayTftPage){relayTftPage=false;tftRelayFrameReady=false;tftMusicFrameReady=false;musicUiRedrawPending=true;}
      else enterPhysicalMenu();
    } else if(clicks==1){
      if(physicalMenuPage!=MENU_CLOSED){
        if(menuMap[4]==4)physicalMenuSelect();
        else if(menuMap[4]==5){if(physicalMenuPage==MENU_HOME)leavePhysicalMenu();else{if(physicalMenuPage==MENU_DISPLAY)saveDisplaySettings();physicalMenuPage=MENU_HOME;physicalMenuSelection=0;physicalMenuFrameReady=false;musicUiRedrawPending=true;}}
        else if(menuMap[4]==0)physicalMenuMove(2);
        else if(menuMap[4]==1)physicalMenuMove(3);
        else if(menuMap[4]==2)physicalMenuChange(2);
        else if(menuMap[4]==3)physicalMenuChange(3);
      } else if(relayTftPage){
        if(relayMap[4]==4)queueRelayToggle(relayTftSelection);
        else if(relayMap[4]==5){relayTftPage=false;tftRelayFrameReady=false;tftMusicFrameReady=false;}
        else if(relayMap[4]==0)relayTftSelection=(uint8_t)(relayTftSelection%4);
        else if(relayMap[4]==1)relayTftSelection=(uint8_t)(4+relayTftSelection%4);
        else if(relayMap[4]==2)relayTftSelection=(uint8_t)((relayTftSelection/4)*4+((relayTftSelection%4+3)%4));
        else if(relayMap[4]==3)relayTftSelection=(uint8_t)((relayTftSelection/4)*4+((relayTftSelection%4+1)%4));
      } else selectJoystickAction(actionMap[4]);
      musicUiRedrawPending=true;
    }
  }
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
        if(c.value>=0&&c.value<playlistCount){const bool resumeNow=playing;const bool wasPaused=paused;currentIndex=c.value;if(resumeNow){playCurrent();}else{if(wasPaused)stopAudio(true);currentTrack=playlist[currentIndex];trackDurationMs=0;seekBaseMs=0;playing=false;paused=false;musicUiRedrawPending=true;}}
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
        volumeGain=constrain(c.gain,0.0f,2.0f);
        portENTER_CRITICAL(&volumeTargetMux); joystickVolumeTarget=volumeGain; portEXIT_CRITICAL(&volumeTargetMux);
        saveMasterVolume(volumeGain);
        if(audioOutput) audioOutput->SetGain(volumeGain);
        break;
      case AC_ALARM:
        if(uploadActive || !safePath(String(c.path)) || !isMP3(String(c.path)) || !SD.exists(String(c.path))) break;
        volumeBeforeAlarm=volumeGain;volumeGain=constrain(c.gain,0.0f,2.0f);portENTER_CRITICAL(&volumeTargetMux);joystickVolumeTarget=volumeGain;portEXIT_CRITICAL(&volumeTargetMux);alarmPlaybackPath=String(c.path);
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
    }else if(!mp3->loop()){
      uint32_t estimatedPos=seekBaseMs;
      if(millis()>=trackStartedMs) estimatedPos+=(uint32_t)((millis()-trackStartedMs)*playbackSpeed);
      const bool endedFarBeforeExpectedEnd=(trackDurationMs>5000 && estimatedPos+3500UL<trackDurationMs);
      if(endedFarBeforeExpectedEnd && !audioRecoveryUsed && currentTrack.length() && SD.exists(currentTrack)){
        Serial.println("[AUDIO] Decoder ended before estimated track end; attempting one recovery");
        String retryPath=currentTrack;
        uint32_t resumeMs=estimatedPos;
        if(trackDurationMs && resumeMs>=trackDurationMs) resumeMs=trackDurationMs>2000?trackDurationMs-2000:0;
        File retryFile=SD.open(retryPath,FILE_READ);
        uint32_t retrySize=retryFile?retryFile.size():0;
        if(retryFile) retryFile.close();
        uint32_t resumeByte=(retrySize && trackDurationMs)?(uint32_t)(((uint64_t)resumeMs*retrySize)/trackDurationMs):0;
        audioRecoveryUsed=true; audioRecoveryStartInProgress=true;
        bool recovered=startTrack(retryPath,resumeByte);
        audioRecoveryStartInProgress=false;
        if(!recovered){Serial.println("[AUDIO] Early-end recovery failed");stopAudio(true);}
      } else { audioRecoveryUsed=false; trackFinished(); }
    }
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
    webServer.handleClient();
    secProcess();secWifiRestart();
    vTaskDelay(pdMS_TO_TICKS(1));
  }
}

static uint32_t lastPeripheralRetryMs=0;static bool sdRecoveryWasDown=false;static bool rtcClockWarningShown=false;
void servicePeripheralRecovery(){const uint32_t now=millis();if(now-lastPeripheralRetryMs<3000UL)return;lastPeripheralRetryMs=now;
if(!rtcAvailable){Wire.end();Wire.begin(RTC_SDA,RTC_SCL);if(rtc.begin()){rtcAvailable=true;Serial.println("[RTC] DS3231 detected; checking clock");}else{clockValid=false;Serial.println("[RTC] DS3231 not detected; retrying");}}
if(rtcAvailable){DateTime rt=rtc.now();bool lost=rtc.lostPower();if(rt.isValid()&&rt.year()>=2024&&rt.year()<=2099&&!lost){setSystemClockFromDateTime(rt);clockValid=true;rtcClockWarningShown=false;}else{clockValid=false;if(!rtcClockWarningShown){Serial.printf("[RTC] DS3231 responds, but clock is invalid: %04d-%02d-%02d %02d:%02d:%02d, lostPower=%s. Set time from web panel.\\n",rt.year(),rt.month(),rt.day(),rt.hour(),rt.minute(),rt.second(),lost?"YES":"NO");rtcClockWarningShown=true;}}}
if(uploadActive||playing||paused)return;if(sdMutex&&xSemaphoreTake(sdMutex,0)!=pdTRUE)return;bool restored=false;
if(sdReady&&SD.cardType()==CARD_NONE){SD.end();sdReady=false;Serial.println("[SD] Card disconnected; retrying mount");}
if(!sdReady){SD.end();bool ok=SD.begin(SD_CS,SPI,10000000);if(!ok||SD.cardType()==CARD_NONE){SD.end();ok=SD.begin(SD_CS,SPI);}if(ok&&SD.cardType()!=CARD_NONE){sdReady=true;sdTotalMiBCached=(uint32_t)(SD.totalBytes()/1048576ULL);sdUsedMiBCached=(uint32_t)(SD.usedBytes()/1048576ULL);currentFolder="/";loadAlarmsFromSD();loadEQSettings();loadRelayNames();loadRelayGroups();buildPlaylist();rebuildMp3PathsCache();if(playlistCount>0){currentIndex=0;currentTrack=playlist[0];}else{currentIndex=-1;currentTrack="";}musicUiRedrawPending=true;restored=true;Serial.printf("[SD] Reconnected; %d MP3 files found\\n",playlistCount);}else if(!sdRecoveryWasDown)Serial.println("[SD] Still unavailable; retrying every 3 seconds");}
sdRecoveryWasDown=!sdReady;if(restored)Serial.println("[SD] Storage services restored");if(sdMutex)xSemaphoreGive(sdMutex);}
void controlTask(void* parameter)
{
  for(;;)
  {
    // Poll input and service the display first; neither waits for the SD mutex.
    processJoystick();

    // Keep TFT controller operations inside controlTask to avoid cross-task SPI races.
    if(tftSettingsApplyPending){
      tftSettingsApplyPending = false;
      applyTftBrightness();
      wakeTftDisplay();
      musicUiRedrawPending = true;
      tftMusicFrameReady = false;
      tftRelayFrameReady = false;
      physicalMenuFrameReady = false;
    }

    if(publicResetRequested&&physicalConfirmKind==0){physicalConfirmKind=3;physicalConfirmVolume=0;physicalConfirmStartedMs=millis();physicalMenuPage=MENU_CONFIRM;physicalMenuSelection=1;physicalMenuFrameReady=false;wakeTftDisplay();musicUiRedrawPending=true;}
    serviceTftUi();

    // Fallback HTTP servicing is deliberately after physical input.
    if(!webTaskHandle){webServer.handleClient();secProcess();secWifiRestart();}

    // Alarm polling is opportunistic: skip this pass rather than block joystick
    // responsiveness while upload/audio tasks own the SD card.
    const bool sdTaken=(!sdMutex)||(xSemaphoreTake(sdMutex,0)==pdTRUE);
    if(sdTaken){
      checkAlarms();
      if(sdMutex)xSemaphoreGive(sdMutex);
    }

    servicePeripheralRecovery();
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

  // Keep the MAX98357A I2S input pins at a defined idle level during boot.
  // This reduces floating-input transients before the audio driver is started.
  pinMode(I2S_BCLK, OUTPUT);
  pinMode(I2S_LRC, OUTPUT);
  pinMode(I2S_DOUT, OUTPUT);
  digitalWrite(I2S_BCLK, LOW);
  digitalWrite(I2S_LRC, LOW);
  digitalWrite(I2S_DOUT, LOW);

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
  if(!audioCommandQueue||!audioCommandAck||!sdMutex) Serial.println("[RTOS] ERROR: audio queue/SD mutex allocation failed");
  RelayWire.begin(RELAY_SDA_PIN,RELAY_SCL_PIN,100000);
  if(sdReady){loadRelayNames();loadRelayGroups();}
  loadManualRelayState();
  uint8_t bootScheduledMask=0;
  struct tm bootRelayTime;
  if(getClockFields(bootRelayTime)){
    for(int i=0;i<alarmCount;i++)if(relayScheduleActive(alarms[i],bootRelayTime))bootScheduledMask|=alarms[i].relayMask;
  }
  const uint8_t bootRelayRequested=(bootScheduledMask & (uint8_t)~manualRelayOverrideMask) |
                                   ((uint8_t)manualRelayMask & (uint8_t)manualRelayOverrideMask);
  const uint8_t bootRelayMask=expandRelayGroups(bootRelayRequested);
  const uint8_t bootRelayOutput=(uint8_t)~bootRelayMask;
  RelayWire.beginTransmission(RELAY_PCF_ADDRESS);
  RelayWire.write(bootRelayOutput);
  if(RelayWire.endTransmission()==0){lastRelayOutput=bootRelayOutput;relayOutputKnown=true;relayEffectiveMask=bootRelayMask;}
  else Serial.println("[RELAY] PCF8574 not detected at 0x20");
  if(alarmMutex) xTaskCreatePinnedToCore(relaySchedulerTask,"relayScheduler",4096,nullptr,2,&relayTaskHandle,0);

  // ----------------------------------------------------------
  // WiFi Access Point
  // ----------------------------------------------------------

  WiFi.mode(WIFI_AP);
  WiFi.setSleep(false);

  loadSec();apStationQueue=xQueueCreate(12,sizeof(PendingApStation));WiFi.onEvent(secEvent);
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
    Serial.println("[RECOVERY] Device-only credentials (USB serial):");
    Serial.printf("[RECOVERY] Device AP MAC: %s\n",WiFi.softAPmacAddress().c_str());
    Serial.printf("[RECOVERY] Wi-Fi SSID: %s\n",wifiSsid.c_str());
    Serial.printf("[RECOVERY] Wi-Fi password: %s\n",wifiPassword.c_str());
    Serial.printf("[RECOVERY] Admin password: %s\n",adminPassword.c_str());
    Serial.printf("[RECOVERY] Web address: http://%s\n",WiFi.softAPIP().toString().c_str());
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
    AP_SSID
  );

  Serial.println(
    "Open: http://192.168.4.1"
  );

  Serial.println();
}

// ============================================================
// LOOP
// ============================================================

void loop()
{
  // Fallback only if the dedicated audio task could not be created.
  if(!audioTaskHandle) serviceAudio();
  delay(1);
}