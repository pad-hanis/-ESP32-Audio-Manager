#include <Arduino.h>
#include <WiFi.h>
#include <WebServer.h>
#include <SPI.h>
#include <SD.h>
#include <TFT_eSPI.h>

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

TFT_eSPI tft = TFT_eSPI();

// ============================================================
// WIFI ACCESS POINT
// ============================================================

const char* AP_SSID = "ESP32-IMAGE-TEST";
const char* AP_PASS = "12345678";

WebServer webServer(80);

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
  float low[2] = {0,0}, midLow[2] = {0,0};
  float playbackSpeed = 1.0f;
  float speedAccumulator = 0.0f;
  void SetPlaybackSpeed(float factor) {
    playbackSpeed = factor;
    speedAccumulator = 0.0f;
  }
  void SetEQ(float b, float m, float t) { bass=b; mid=m; treble=t; gb=powf(10.0f,b/20.0f)-1.0f; gm=powf(10.0f,m/20.0f)-1.0f; gt=powf(10.0f,t/20.0f)-1.0f; }
  bool ConsumeSample(int16_t sample[2]) override {
    // Fast playback by controlled sample dropping; I2S clock stays at the
    // MP3 source rate, which avoids unsupported clock rates on MAX98357A.
    float nextAccumulator = speedAccumulator + 1.0f;
    if (nextAccumulator + 0.0001f < playbackSpeed) {
      speedAccumulator = nextAccumulator;
      return true;
    }
    nextAccumulator -= playbackSpeed;
    // Lightweight 3-band tone shaping (low/mid/high shelves approximated with
    // one-pole splits); no blocking, allocation, or I/O in the audio callback.
    const float aLow=0.075f, aMid=0.42f;
    for(int c=0;c<2;c++) {
      float x=(float)sample[c];
      low[c] += aLow*(x-low[c]);
      midLow[c] += aMid*(x-midLow[c]);
      float lo=low[c], md=midLow[c]-low[c], hi=x-midLow[c];
      float y=x + gb*lo + gm*md + gt*hi;
      if(y>32767)y=32767; if(y<-32768)y=-32768;
      sample[c]=(int16_t)y;
    }
    bool accepted = AudioOutputI2S::ConsumeSample(sample);
    if (accepted) speedAccumulator = nextAccumulator;
    return accepted;
  }
};
PadhanisAudioOutputI2SEQ* audioOutput = nullptr;
float eqBass=0.0f, eqMid=0.0f, eqTreble=0.0f;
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
const int JOY_ACTIVATE_DELTA = 900; // require a clear deflection; logs showed false triggers near 650
const int JOY_RELEASE_DELTA  = 400; // neutral window for re-arming
const uint32_t JOY_SAMPLE_INTERVAL_MS = 25;
const uint32_t JOY_NEUTRAL_STABLE_MS = 250;
const uint32_t JOY_DIRECTION_STABLE_MS = 100;
uint32_t joyLastActionMs=0, joyLastPressMs=0;
uint32_t joyNeutralSinceMs=0, joyCandidateSinceMs=0;
// Volume starts changing only after a deliberate 1-second hold.
uint32_t joyVolumeHoldSinceMs=0, joyVolumeRepeatMs=0;
const uint32_t JOY_VOLUME_HOLD_DELAY_MS = 1000;
const uint32_t JOY_VOLUME_REPEAT_MS = 120;
const float JOY_VOLUME_STEP = 0.01f; // 1% per repeat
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
volatile bool volumeChangePending = false;
float requestedVolumeGain = 0.25f;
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
enum AudioCommandType : uint8_t { AC_PLAY, AC_PAUSE, AC_STOP, AC_NEXT, AC_PREVIOUS, AC_PLAY_INDEX, AC_SEEK, AC_TOGGLE, AC_ALARM };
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
  audioOutput->SetEQ(eqBass,eqMid,eqTreble);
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
:focus-visible{outline:2px solid var(--cyan);outline-offset:3px}button:active:not(:disabled){transform:translateY(1px)}button:focus-visible,a:focus-visible,input:focus-visible,select:focus-visible{outline-offset:3px}button,input,select{font:inherit}button{color:var(--text);background:rgba(255,255,255,.07);border:1px solid var(--border);border-radius:13px;padding:9px 13px;min-height:42px;cursor:pointer;transition:border-color .15s,background .15s}button:hover:not(:disabled){border-color:var(--cyan)}button:disabled{opacity:.45;cursor:not-allowed}a{color:inherit}.app{display:grid;min-height:100vh}.nav{position:fixed;bottom:0;inset-inline:0;z-index:5;background:rgba(5,11,31,.95);backdrop-filter:blur(14px);border-top:1px solid var(--border);padding:8px 5px calc(8px + env(safe-area-inset-bottom))}.brand{display:none}#tabs{display:flex;gap:3px}#tabs a{flex:1;display:flex;flex-direction:column;align-items:center;justify-content:center;gap:2px;padding:7px 2px;min-height:58px;color:var(--muted);text-decoration:none;font-size:10.5px;text-align:center;line-height:1.3;border-radius:12px}#tabs a i{font-style:normal;font-size:20px}#tabs a.on{color:var(--cyan);background:rgba(34,211,238,.10)}.navfoot{display:none}main{width:100%;max-width:1000px;margin:auto;padding:18px 14px 100px}.top{display:flex;align-items:center;justify-content:space-between;gap:12px;margin:2px 0 18px}.top h1{margin:0;font-size:clamp(20px,4vw,28px);letter-spacing:-.3px}.top p{margin:3px 0 0;color:var(--muted);font-size:13px}.pill{display:inline-flex;align-items:center;gap:6px;padding:4px 11px;border-radius:99px;font-size:12px;background:rgba(255,255,255,.08);color:var(--muted);white-space:nowrap}.pill:before{content:"";width:7px;height:7px;border-radius:50%;background:currentColor}.pill.ok{background:rgba(52,211,153,.14);color:var(--ok)}.pill.bad{background:rgba(255,107,129,.14);color:var(--bad)}.pg{display:none}.pg.on{display:block;animation:appear .18s ease-out}@keyframes appear{from{opacity:.65;transform:translateY(3px)}to{opacity:1;transform:none}}.card{background:var(--panel);border:1px solid var(--border);border-radius:20px;padding:18px;margin-bottom:14px;backdrop-filter:blur(12px);box-shadow:var(--shadow);min-width:0}.card h2,.card h3{margin:0 0 12px;font-size:16px}.muted,.note{color:var(--muted)}.note{font-size:12.5px;margin:8px 0}.small{font-size:12px}.split{display:grid;grid-template-columns:1fr;gap:14px}.player{text-align:center}.eyebrow{font-size:11px;color:var(--cyan);letter-spacing:1px}.art{width:90px;height:90px;margin:10px auto 12px;border-radius:50%;display:grid;place-items:center;font-size:40px;background:conic-gradient(from 200deg,var(--cyan),var(--magenta),var(--cyan));color:#050b1f;box-shadow:0 0 35px rgba(34,211,238,.13)}.trk{font-size:18px;font-weight:700;word-break:break-word;direction:auto;min-height:30px}.state{font-size:12px;color:var(--muted);margin-top:3px}.ctl{direction:ltr;display:flex;justify-content:center;align-items:center;gap:9px;margin:17px 0 8px}.ctl button{width:48px;height:48px;border-radius:50%;padding:0;font-size:20px}.ctl .main{width:62px;height:62px;background:linear-gradient(135deg,var(--cyan),#3b82f6);color:#04101f;border:0;font-size:24px}.modes{display:flex;flex-wrap:wrap;gap:7px;justify-content:center;margin:12px 0}.modes button{font-size:12px;padding:7px 10px;min-height:36px}.modes button.on,.primary{background:linear-gradient(135deg,#0891b2,#7c3aed);border-color:transparent}.volhead{display:flex;align-items:center;justify-content:space-between;gap:10px;margin-top:15px;font-size:13px}.volhead strong{color:var(--cyan);direction:ltr}input[type=range]{direction:ltr;width:100%;accent-color:var(--cyan);height:30px;margin:3px 0}.home-seek-row{display:flex;direction:ltr;align-items:center;gap:10px}.home-seek-row input{flex:1;min-width:0}.speed-chip{min-width:58px;font-weight:800;color:var(--cyan);border-color:var(--cyan);direction:ltr}.quick-relay-head{margin-top:16px;margin-bottom:9px;text-align:right;font-size:13px;font-weight:700}.quick-relay-grid{display:grid;grid-template-columns:repeat(4,minmax(0,1fr));gap:7px}.quick-relay-grid button{min-width:0;padding:8px 4px;font-size:12px;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}.quick-relay-grid button.on{background:rgba(16,185,129,.2);border-color:var(--ok);color:var(--ok)}.hint{font-size:11px;color:var(--muted);text-align:right}.sys{display:grid;grid-template-columns:auto minmax(0,1fr);gap:9px 14px;margin:0;font-size:13px}.sys dt{color:var(--muted)}.sys dd{margin:0;word-break:break-word;text-align:left;direction:auto}.banner{padding:13px;border-radius:14px;margin-bottom:14px;border:1px solid var(--magenta);background:rgba(217,70,239,.09);font-size:13px}.banner code,.note code{direction:ltr;unicode-bidi:isolate;font-size:12px}.sectionhead{display:flex;align-items:center;justify-content:space-between;gap:12px;margin-bottom:12px}.sectionhead h2{margin:0}.crumbs{display:flex;flex-wrap:wrap;align-items:center;gap:6px;margin:10px 0}.crumbs button{font-size:12px;min-height:34px;padding:5px 10px}.list{display:grid;gap:7px}.item{display:flex;align-items:center;gap:8px;padding:10px;border-radius:14px;background:rgba(255,255,255,.045);border:1px solid rgba(90,140,255,.1);min-width:0}.item .nm{flex:1;min-width:0;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}.item small{display:block;color:var(--muted);white-space:normal;font-size:11px}.item button{min-width:40px;padding:5px 10px;min-height:38px}.danger{color:var(--bad)}.empty{padding:18px;text-align:center;border:1px dashed var(--border);border-radius:15px;color:var(--muted);font-size:13px}.formrow{display:grid;grid-template-columns:1fr;gap:10px}.field label{display:block;color:var(--muted);font-size:12px;margin-bottom:4px}.field input,.field select{width:100%;padding:10px 12px;margin:0;color:var(--text);background:rgba(2,8,28,.65);border:1px solid var(--border);border-radius:12px;min-height:44px}.field input[type=file]{padding:8px}.uploadbtn{width:100%;margin-top:9px;background:linear-gradient(135deg,#0891b2,#7c3aed);border:0}.progress{width:100%;height:10px;margin:10px 0;accent-color:var(--cyan)}.todo{display:flex;flex-wrap:wrap;gap:8px}.todo span{padding:5px 10px;border:1px dashed var(--magenta);border-radius:99px;font-size:12px;color:#f0abfc}.settingrow{display:flex;align-items:flex-start;justify-content:space-between;gap:12px;padding:12px 0;border-bottom:1px solid rgba(90,140,255,.12)}.settingrow:last-child{border-bottom:0}.settingrow span:first-child{color:var(--muted)}#toasts{position:fixed;top:10px;inset-inline:10px;z-index:9;display:grid;gap:6px;pointer-events:none}.toast{background:#0b1b3d;border:1px solid var(--cyan);border-radius:12px;padding:10px 14px;max-width:440px;margin:auto;box-shadow:var(--shadow);font-size:13px}.toast.bad{border-color:var(--bad)}.footnote{text-align:center;color:var(--muted);font-size:11px;margin:22px 0 0}
@media(min-width:760px){.app{grid-template-columns:240px minmax(0,1fr)}.nav{position:sticky;top:0;height:100vh;border:0;border-inline-end:1px solid var(--border);padding:24px 13px;display:flex;flex-direction:column}.brand{display:block;font-size:18px;font-weight:bold;margin-bottom:22px;padding:0 8px}.brand b{color:var(--cyan)}#tabs{flex-direction:column;gap:4px}#tabs a{flex-direction:row;justify-content:flex-start;gap:11px;font-size:14px;padding:12px;text-align:right}#tabs a i{width:28px;text-align:center}.navfoot{display:block;margin-top:auto;padding:12px 8px;border-top:1px solid var(--border)}main{padding:30px 28px 40px}.split{grid-template-columns:minmax(0,1.25fr) minmax(0,.85fr)}.formrow{grid-template-columns:1fr 1fr}.formrow .full{grid-column:1/-1}}
@media(min-width:1120px){main{padding-inline:40px}}
@media(prefers-reduced-motion:reduce){*,*::before,*::after{scroll-behavior:auto!important;animation:none!important;transition:none!important}}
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
        <div class="eyebrow">LOCAL AUDIO PLAYER</div><div class="art" aria-hidden="true">♫</div>
        <div id="trk" class="trk">در حال دریافت وضعیت…</div><div id="st" class="state">در انتظار ESP32</div>
        <div class="ctl" aria-label="کنترل پخش">
          <button data-a="/prev" aria-label="ترک قبلی" title="قبلی">⏮</button>
          <button data-a="/play" class="main" aria-label="پخش">▶</button>
          <button data-a="/pause" aria-label="مکث">Ⅱ</button>
          <button data-a="/stop" aria-label="توقف">■</button>
          <button data-a="/next" aria-label="ترک بعدی">⏭</button>
        </div>
        <div id="modes" class="modes">
          <button data-m="once">یک‌بار</button><button data-m="repeat1">تکرار همین</button><button data-m="repeatall">تکرار همه</button><button data-m="shuffle">تصادفی</button>
        </div>
        <div class="volhead"><label for="homeSeekbar">موقعیت پخش موسیقی</label><strong id="homePtime">00:00 / 00:00</strong></div>
        <div class="home-seek-row"><input id="homeSeekbar" type="range" min="0" max="100" step="1" value="0" aria-label="جابه‌جایی در موسیقی"><button id="homeSpeed" type="button" class="speed-chip" aria-label="تغییر سرعت پخش">1×</button></div>
        <div class="hint">با هر بار لمس سرعت به‌ترتیب ۱، ۱٫۵، ۲، ۲٫۵، ۳ و دوباره ۱ برابر می‌شود.</div>
        <div class="volhead"><label for="vol">بلندی صدای بلندگو (۰ تا ۱۲۰٪)</label><strong id="vv">—</strong></div>
        <input id="vol" type="range" min="0" max="120" step="1" value="25" aria-label="بلندی صدای بلندگو">
        <div class="hint">حداکثر تقویت دیجیتال به ۱۲۰٪ محدود شده است.</div>
        <div class="quick-relay-head">کنترل دستی رله‌ها</div>
        <div id="quickRelays" class="quick-relay-grid"><div class="empty">در حال دریافت نام رله‌ها…</div></div>
      </article>
      <article class="card"><h2>وضعیت سیستم</h2><dl id="sys" class="sys"><dt>اتصال</dt><dd>در حال بررسی</dd></dl><p class="note">این اطلاعات از فریمور ESP32 دریافت می‌شود. امکاناتی که فریمور ندارد، به‌صورت قابلیت فعال نمایش داده نمی‌شوند.</p></article>
    </div>
    <article class="card"><h2>دسترسی سریع</h2><div class="modes" style="justify-content:flex-start"><button class="primary" onclick="location.hash='#files'">باز کردن کارت حافظه</button><button onclick="location.hash='#settings'">مشاهده تنظیمات</button></div><p class="note">برای کارکرد این صفحه، به شبکه Wi-Fi خود ESP32 وصل شوید و آدرس محلی دستگاه را در مرورگر باز کنید.</p></article>
  </section>
  <section id="player" class="pg">
    <article class="card player"><div class="eyebrow">NOW PLAYING</div><div class="art" aria-hidden="true">♫</div><div id="ptrk" class="trk">موسیقی انتخاب نشده</div><div id="pst" class="state">آماده پخش</div><div class="ctl"><button data-a="/prev" title="موسیقی قبلی">⏮</button><button data-a="/play" class="main" title="پخش / ادامه">▶</button><button data-a="/stop" title="توقف از ابتدا">■</button><button data-a="/next" title="موسیقی بعدی">⏭</button></div><div class="volhead"><label for="seekbar">زمان موسیقی</label><strong id="ptime">00:00 / 00:00</strong></div><input id="seekbar" type="range" min="0" max="100" step="1" value="0" aria-label="جابه‌جایی در موسیقی"><div class="volhead"><label for="pvol">صدای خروجی (۰ تا ۱۲۰٪)</label><strong id="pvv">—</strong></div><input id="pvol" type="range" min="0" max="120" step="1" value="25"><p class="note">برای جلوگیری از تقه و لگ، تغییر صدا پس از رسیدن درخواست به فریمور اعمال می‌شود. بالاتر از ۱۰۰٪ ممکن است اعوجاج ایجاد کند.</p></article>
    <article class="card"><h2>اکولایزر سه‌باند</h2><p class="note">تنظیم صدا در مسیر PCM اعمال می‌شود؛ محدوده هر باند از ‎−۱۲ تا ‎+۱۲ دسی‌بل است.</p><div class="volhead"><label for="eqbass">Bass</label><strong id="eqbv">0 dB</strong></div><input id="eqbass" type="range" min="-12" max="12" value="0" step="1"><div class="volhead"><label for="eqmid">Mid</label><strong id="eqmv">0 dB</strong></div><input id="eqmid" type="range" min="-12" max="12" value="0" step="1"><div class="volhead"><label for="eqtreble">Treble</label><strong id="eqtv">0 dB</strong></div><input id="eqtreble" type="range" min="-12" max="12" value="0" step="1"><button id="eqapply" class="primary">اعمال اکولایزر</button></article>
    <article class="card"><div class="sectionhead"><h2>انتخاب موسیقی</h2><button onclick="location.hash='#files'">مرور پوشه‌ها</button></div><div id="playerlist" class="list"><div class="empty">برای انتخاب موسیقی، کارت حافظه را باز کنید.</div></div></article>
  </section>
  <section id="alarms" class="pg">
    <article class="card"><h2>ساعت دستگاه</h2><div id="alban" class="banner">در حال بررسی ساعت…</div><form id="clockform" class="formrow"><div class="field full"><label for="clockdt">تاریخ و ساعت</label><input id="clockdt" name="dt" type="datetime-local" required></div><button class="primary" type="submit">تنظیم ساعت دستگاه</button></form><p class="note">برای حفظ ساعت پس از قطع برق، ماژول DS3231 باید نصب باشد.</p></article>
    <article class="card"><h2>افزودن زنگ</h2><form id="alarmform" class="formrow"><div class="field"><label>نام زنگ</label><input name="alarmName" maxlength="48" value="زنگ جدید" required></div><div class="field"><label>ساعت</label><input name="alarmTime" type="time" required></div><div class="field"><label>موسیقی (اختیاری برای برنامه رله‌ای)</label><select id="alarmFile" name="alarmFile"><option value="">در حال بارگذاری فایل‌ها…</option></select></div><div class="field"><label>ساعت پایان گروه رله</label><input name="relayEndTime" type="time"></div><div class="field full"><label>رله‌های این برنامه</label><div class="modes"><label><input type="checkbox" name="r0"> <span id="relayLabel0">رله ۱</span></label><label><input type="checkbox" name="r1"> <span id="relayLabel1">رله ۲</span></label><label><input type="checkbox" name="r2"> <span id="relayLabel2">رله ۳</span></label><label><input type="checkbox" name="r3"> <span id="relayLabel3">رله ۴</span></label><label><input type="checkbox" name="r4"> <span id="relayLabel4">رله ۵</span></label><label><input type="checkbox" name="r5"> <span id="relayLabel5">رله ۶</span></label><label><input type="checkbox" name="r6"> <span id="relayLabel6">رله ۷</span></label><label><input type="checkbox" name="r7"> <span id="relayLabel7">رله ۸</span></label></div></div><div class="field"><label>الگو</label><select name="schedule" id="schedule"><option value="daily">هر روز</option><option value="workdays">شنبه تا چهارشنبه</option><option value="weekend">پنجشنبه و جمعه</option><option value="custom">روزهای انتخابی</option><option value="once">یک‌بار در تاریخ مشخص</option></select></div><div class="field" id="datefield" hidden><label>تاریخ زنگ یک‌باره</label><input name="alarmDate" type="date"></div><div class="field"><label>تعداد پخش (۱ تا ۲۰)</label><input name="alarmRepeat" type="number" min="1" max="20" value="1" required></div><div class="field"><label>صدای زنگ (۰ تا ۱۲۰٪)</label><input name="alarmGain" type="number" min="0" max="1.2" step="0.05" value="0.5" required></div><div class="field"><label><input name="alarmEnabled" type="checkbox" checked> فعال باشد</label></div><div id="customdays" class="field full" hidden><label>روزهای هفته (شنبه تا جمعه)</label><div class="modes"><label><input type="checkbox" name="d0" checked> ش</label><label><input type="checkbox" name="d1" checked> ی</label><label><input type="checkbox" name="d2" checked> د</label><label><input type="checkbox" name="d3" checked> س</label><label><input type="checkbox" name="d4" checked> چ</label><label><input type="checkbox" name="d5"> پ</label><label><input type="checkbox" name="d6"> ج</label></div></div><button class="uploadbtn" type="submit">ذخیره زنگ</button></form></article>
    <article class="card"><h2>زنگ‌های ذخیره‌شده</h2><div id="allist" class="list"><div class="empty">در حال بارگذاری…</div></div></article>
  </section>
  <section id="files" class="pg">
    <article class="card"><div class="sectionhead"><h2>مدیریت کارت حافظه</h2><div><button id="new-folder">＋ پوشه جدید</button> <button id="refresh-files">↻ تازه‌سازی</button></div></div><div class="muted small">پوشه فعلی</div><div id="folder" dir="auto">/</div><div id="crumbs" class="crumbs"></div><div id="flist" class="list"><div class="empty">در حال خواندن کارت…</div></div></article>
    <article class="card"><h2>بارگذاری فایل صوتی</h2><p class="note">فقط فایل MP3 پشتیبانی می‌شود. هنگام شروع بارگذاری، پخش موسیقی متوقف می‌شود تا کارت حافظه تماماً روی دریافت فایل تمرکز کند. فایل ابتدا به‌صورت موقت نوشته و پس از بررسی اندازه، جایگزین نهایی می‌شود.</p><form id="up"><div class="field"><label for="upf">انتخاب فایل MP3</label><input id="upf" type="file" accept=".mp3,audio/mpeg" required></div><button class="uploadbtn" type="submit">بارگذاری در پوشه فعلی</button><progress id="prog" class="progress" max="100" value="0" hidden></progress></form></article>
  </section>
  <section id="today" class="pg"><article class="card"><h2>برنامه امروز</h2><p id="tdate" class="muted"></p><div id="tlist"><div class="banner">برنامه امروز تا زمان اضافه شدن زمان‌بند واقعی و API ساعت در فریمور قابل محاسبه نیست.</div></div></article></section>
  <section id="settings" class="pg">
    <article class="card"><h2>اطلاعات دستگاه</h2><dl id="sinfo" class="sys"></dl></article>
     <article class="card"><h2>نام‌گذاری ۸ رله</h2><form id="relaynames" class="formrow"><div class="field"><label>نام رله ۱</label><input name="relayName0" maxlength="32" required></div><div class="field"><label>نام رله ۲</label><input name="relayName1" maxlength="32" required></div><div class="field"><label>نام رله ۳</label><input name="relayName2" maxlength="32" required></div><div class="field"><label>نام رله ۴</label><input name="relayName3" maxlength="32" required></div><div class="field"><label>نام رله ۵</label><input name="relayName4" maxlength="32" required></div><div class="field"><label>نام رله ۶</label><input name="relayName5" maxlength="32" required></div><div class="field"><label>نام رله ۷</label><input name="relayName6" maxlength="32" required></div><div class="field"><label>نام رله ۸</label><input name="relayName7" maxlength="32" required></div><button class="primary" type="submit">ذخیره نام رله‌ها</button></form><p class="note">PCF8574 با آدرس 0x20، باس مستقل GPIO16 و GPIO17، خروجی active-low.</p></article>
    <article class="card"><h2>کنترل جوی‌استیک</h2><p class="note">ورودی آنالوگ: X=GPIO34، Y=GPIO35، کلید=GPIO4. بالا/پایین: آهنگ قبلی/بعدی؛ چپ/راست: کاهش/افزایش نرم صدا؛ کلیک کوتاه: پخش/مکث؛ نگه‌داشتن کلید: باز/بستن منوی موسیقی روی TFT. در منوی TFT بالا/پایین آهنگ را انتخاب می‌کند و کلیک آن را پخش می‌کند.</p><div class="settingrow"><span>جوی‌استیک</span><strong>فعال در فریمور (پایه‌های قابل تنظیم)</strong></div><div class="settingrow"><span>حرکت چپ/راست</span><strong>بالا/پایین: قبلی/بعدی · چپ/راست: ولوم</strong></div><div class="settingrow"><span>کلید</span><strong>کلیک: پخش/مکث · نگه‌داشتن: منوی TFT</strong></div></article>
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
function req(path,o={},ms=7000){const run=()=>{const c=new AbortController(),t=setTimeout(()=>c.abort(),ms);return fetch(path,Object.assign({signal:c.signal,cache:'no-store'},o)).finally(()=>clearTimeout(t))};const p=q.then(run,run);q=p.catch(()=>{});return p}
function toast(m,bad=false){const t=h('div',{class:'toast'+(bad?' bad':'')},m);$('#toasts').append(t);setTimeout(()=>t.remove(),4200)}
function setConn(ok,msg){for(const s of ['#conn','#conn2']){const c=$(s);if(c){c.textContent=msg;c.className='pill '+(ok?'ok':'bad')}}}
function tmText(){return TM?new Intl.DateTimeFormat('fa-IR-u-ca-persian',{dateStyle:'full',timeStyle:'short'}).format(new Date(TM.y,TM.m-1,TM.d,TM.h,TM.i,TM.s||0)):(tmOK===false?'نیازمند پشتیبانی ساعت RTC در فریمور':'نامشخص')}
async function status(){try{const r=await req('/api/status');if(!r.ok)throw Error('status');S=await r.json();fails=0;setConn(true,'متصل');renderHome();if(page==='settings')renderSettings()}catch(e){fails++;if(fails>1)S=null;setConn(false,fails>1?'ارتباط با ESP32 قطع است':'در انتظار ESP32…');renderHome()}}
async function loadTime(){try{const r=await req('/api/time');tmOK=r.ok;TM=r.ok?await r.json():null}catch(e){tmOK=false;TM=null}if(page==='home')renderHome()}
function mmss(ms){ms=Math.max(0,Math.floor((Number(ms)||0)/1000));return String(Math.floor(ms/60)).padStart(2,'0')+':'+String(ms%60).padStart(2,'0')}
function renderHome(){const ok=!!S;if(ok){const dur=Number(S.durationMs)||0,pos=Number(S.positionMs)||0;const bar=$('#homeSeekbar');if(bar&&document.activeElement!==bar)bar.value=dur?Math.min(100,Math.round(pos*100/dur)):0;const tm=$('#homePtime');if(tm)tm.textContent=mmss(pos)+' / '+mmss(dur);const sp=$('#homeSpeed');if(sp)sp.textContent=(Number(S.speed)||1)+'×';const relayMask=Number(S.relayMask)||0;$$('#quickRelays button[data-quick-relay]').forEach(b=>{const active=(relayMask&(1<<Number(b.dataset.quickRelay)))!==0;b.classList.toggle('on',active);b.setAttribute('aria-pressed',active?'true':'false')})}if($('#seekbar')&&ok){const dur=Number(S.durationMs)||0,pos=Number(S.positionMs)||0;if(document.activeElement!==$('#seekbar'))$('#seekbar').value=dur?Math.min(100,Math.round(pos*100/dur)):0;$('#ptime').textContent=mmss(pos)+' / '+mmss(dur)}if($('#eqbass')&&ok){if(document.activeElement!==$('#eqbass'))$('#eqbass').value=S.bass||0;if(document.activeElement!==$('#eqmid'))$('#eqmid').value=S.mid||0;if(document.activeElement!==$('#eqtreble'))$('#eqtreble').value=S.treble||0;$('#eqbv').textContent=($('#eqbass').value>0?'+':'')+$('#eqbass').value+' dB';$('#eqmv').textContent=($('#eqmid').value>0?'+':'')+$('#eqmid').value+' dB';$('#eqtv').textContent=($('#eqtreble').value>0?'+':'')+$('#eqtreble').value+' dB'}$('#trk').textContent=ok?(S.track||'هیچ ترکی پخش نمی‌شود'):'—';$('#st').textContent=ok?(S.playing?'در حال پخش':S.paused?'در مکث':'متوقف'):'وضعیت نامشخص';if($('#ptrk'))$('#ptrk').textContent=ok?(S.track||'موسیقی انتخاب نشده'):'—';if($('#pst'))$('#pst').textContent=ok?(S.playing?'در حال پخش':S.paused?'در مکث':'متوقف'):'وضعیت نامشخص';if($('#pvol')&&ok&&document.activeElement!==$('#pvol'))$('#pvol').value=S.volume;if($('#pvv'))$('#pvv').textContent=ok?fa(S.volume)+'٪':'—';$$('#modes button').forEach((b,i)=>b.classList.toggle('on',ok&&S.mode===i));if(ok&&document.activeElement!==$('#vol'))$('#vol').value=S.volume;$('#vv').textContent=ok?fa(S.volume)+'٪':'—';$$('.ctl button,#modes button,#vol').forEach(b=>b.disabled=!ok);const dl=$('#sys');dl.replaceChildren();const row=(k,v)=>dl.append(h('dt',{},k),h('dd',{},v));row('اتصال',$('#conn').textContent);if(ok){row('پوشه فعال',S.folder||'/');row('تعداد فایل‌های صوتی',fa(S.count||0));row('کارت حافظه',S.sdTotal!=null?`${fa(S.sdUsed)} از ${fa(S.sdTotal)} مگابایت`:'اطلاعات ظرفیت موجود نیست');if(S.upload)row('بارگذاری','در حال انجام')}row('ساعت و تاریخ',tmText())}
async function act(path){try{const r=await req(path);if(!r.ok)throw Error('request');await status();if(/^\/(play|next|prev|playfile)/.test(path)&&S&&!S.playing&&!S.paused)toast('پخش آغاز نشد؛ فایل یا فهرست پخش را بررسی کنید',true)}catch(e){toast('درخواست ناموفق بود؛ ارتباط ESP32 را بررسی کنید',true)}}
$$('.ctl button').forEach(b=>b.addEventListener('click',()=>act(b.dataset.a)));
if($('#pvol')){$('#pvol').addEventListener('change',async e=>{const v=Math.min(120,Math.max(0,+e.target.value));await act('/volume?v='+v)})}
$$('#modes button').forEach(b=>b.addEventListener('click',()=>act('/mode?m='+b.dataset.m)));
$('#vol').addEventListener('input',e=>$('#vv').textContent=fa(e.target.value)+'٪');
$('#vol').addEventListener('change',async e=>{const v=Math.min(120,Math.max(0,+e.target.value));await act('/volume?v='+v);if(S&&S.volume!==v)toast('مقدار اعمال‌شده: '+fa(S.volume)+'٪',true)});
function fmt(b){return b==null?'':b<1024?fa(b)+' B':b<1048576?fa(Math.round(b/1024))+' KB':fa((b/1048576).toFixed(1))+' MB'}
function full(n){return (F==='/'?'':F)+'/'+n}
async function fileOp(url){try{const r=await req(url);if(!r.ok)throw Error(await r.text());await loadFiles(F);toast('عملیات فایل انجام شد')}catch(e){toast('عملیات انجام نشد: '+(e.message||'خطا'),true)}}function GenDownload(path){location.href='/download?path='+encodeURIComponent(path)}
async function loadFiles(go){const box=$('#flist');box.replaceChildren(h('div',{class:'empty'},'در حال بارگذاری…'));try{if(go!==undefined&&go!==F){const r=await req('/folder?path='+encodeURIComponent(go));if(!r.ok)throw Error('folder')}await status();if(!S)throw Error('status');F=S.folder||'/';$('#folder').textContent=F;const r=await req('/api/list');if(!r.ok)throw Error('list');CUR=await r.json();CUR.sort((a,b)=>(Number(b.d)-Number(a.d))||a.n.localeCompare(b.n));box.replaceChildren();if($('#playerlist')){const pb=$('#playerlist');pb.replaceChildren();for(const it of CUR){if(it.d)continue;const p=it.p||full(it.n);pb.append(h('div',{class:'item'},h('span',{class:'nm',dir:'auto'},'🎵 '+it.n),h('button',{class:'primary',onclick:()=>{location.hash='#player';act('/playfile?i='+it.i)}},'انتخاب و پخش')))}}if(F!=='/')box.append(h('div',{class:'item'},h('span',{class:'nm'},'📁 ..'),h('button',{onclick:()=>loadFiles(F.substring(0,F.lastIndexOf('/'))||'/')},'بالا')));if(!CUR.length)box.append(h('div',{class:'empty'},'این پوشه فایل MP3 یا زیرپوشه‌ای ندارد.'));for(const it of CUR){const path=it.p||full(it.n);const row=h('div',{class:'item'},h('span',{class:'nm',dir:'auto'},(it.d?'📁 ':'🎵 ')+it.n,h('small',{},it.d?'پوشه':fmt(it.s))));if(it.d){row.append(h('button',{onclick:()=>loadFiles(path)},'باز'),h('button',{class:'danger',onclick:async()=>{if(confirm('پوشه خالی حذف شود؟')){try{const r=await req('/rmdir?path='+encodeURIComponent(path));if(!r.ok)throw Error();await loadFiles(F);toast('پوشه حذف شد')}catch(_){toast('پوشه حذف نشد؛ احتمالاً خالی نیست',true)}}}},'حذف'))}else{const pl=h('button',{'aria-label':'پخش فایل',onclick:()=>act('/playfile?i='+it.i)},'▶');if(!(it.i>=0))pl.disabled=true;row.append(pl,h('button',{onclick:()=>{const n=prompt('نام جدید (بدون پسوند):',it.n.replace(/\.mp3$/i,''));if(n)fileOp('/rename?path='+encodeURIComponent(path)+'&name='+encodeURIComponent(n))}},'نام'),h('button',{onclick:()=>{const dst=prompt('مسیر مقصد کامل روی کارت SD:',(F==='/'?'':F+'/')+it.n.replace(/\.mp3$/i,'_copy.mp3'));if(dst)fileOp('/copy?path='+encodeURIComponent(path)+'&dest='+encodeURIComponent(dst))}},'کپی'),h('button',{onclick:()=>{const dst=prompt('مسیر مقصد کامل روی کارت SD:',(F==='/'?'':F+'/')+it.n);if(dst)fileOp('/move?path='+encodeURIComponent(path)+'&dest='+encodeURIComponent(dst))}},'انتقال'),h('button',{onclick:()=>GenDownload(path)},'دریافت'),h('button',{class:'danger','aria-label':'حذف فایل',onclick:()=>del(it.n,path)},'×'))}box.append(row)}const c=$('#crumbs');c.replaceChildren(h('button',{onclick:()=>loadFiles('/')},'ریشه'));let acc='';F.split('/').filter(Boolean).forEach(s=>{acc+='/'+s;const p=acc;c.append(h('span',{},'›'),h('button',{onclick:()=>loadFiles(p)},s))})}catch(e){box.replaceChildren(h('div',{class:'empty'},'خواندن کارت حافظه ناموفق بود. اتصال یا کارت SD را بررسی کنید.'));toast('بارگذاری فهرست فایل ناموفق بود',true)}}
async function del(n,p){if(!confirm(`فایل «${n}» برای همیشه حذف شود؟`))return;try{const r=await req('/delete?path='+encodeURIComponent(p));if(!r.ok)throw Error('delete');await loadFiles(F);toast('درخواست حذف ارسال شد')}catch(e){toast('حذف ناموفق بود',true)}}
$('#refresh-files').addEventListener('click',()=>loadFiles());
$('#new-folder').addEventListener('click',async()=>{const name=prompt('نام پوشه جدید (فقط حروف، عدد، خط تیره یا زیرخط):');if(!name)return;try{const r=await req('/mkdir?name='+encodeURIComponent(name));if(!r.ok)throw Error();await loadFiles(F);toast('درخواست ساخت پوشه انجام شد')}catch(_){toast('ساخت پوشه ناموفق بود؛ نام یا کارت حافظه را بررسی کنید',true)}});
function sendUploadChunk(blob,name,offset,total){return new Promise((resolve,reject)=>{const fd=new FormData();fd.append('file',blob,name);const x=new XMLHttpRequest();x.open('POST','/upload?offset='+offset+'&total='+total+'&chunk='+blob.size);x.timeout=240000;x.onload=()=>{if(x.status>=200&&x.status<300)resolve();else reject(Error('HTTP '+x.status))};x.onerror=()=>reject(Error('network'));x.ontimeout=()=>reject(Error('timeout'));x.send(fd)})}
$('#up').addEventListener('submit',async e=>{e.preventDefault();const f=$('#upf').files[0];if(!f||busy)return;if(!/\.mp3$/i.test(f.name)){toast('فقط فایل MP3 پشتیبانی می‌شود',true);return}const pr=$('#prog'),chunkSize=16384;busy=true;pr.hidden=false;pr.value=0;let committed=false;try{for(let offset=0;offset<f.size;offset+=chunkSize){const blob=f.slice(offset,Math.min(f.size,offset+chunkSize));await sendUploadChunk(blob,f.name,offset,f.size);pr.value=Math.round((offset+blob.size)*100/f.size)}const finish=await fetch('/upload-finish?total='+f.size,{method:'POST',cache:'no-store'});if(!finish.ok)throw Error('finish '+finish.status);committed=true;await loadFiles(F);const ok=CUR.some(i=>i.n===f.name);toast(ok?'بارگذاری انجام شد':'فایل روی کارت تأیید نشد؛ نام یا فضای کارت را بررسی کنید',!ok);$('#up').reset()}catch(err){try{await fetch('/upload-cancel',{method:'POST',cache:'no-store'})}catch(_){}toast('بارگذاری کامل نشد؛ '+(err.message||'خطا'),true)}finally{busy=false;pr.hidden=true;if(!committed)pr.value=0}});
function renderQuickRelays(){const box=$('#quickRelays');if(!box)return;box.replaceChildren();const mask=Number(S&&S.relayMask)||0;RELAY_NAMES.forEach((name,i)=>{const b=h('button',{type:'button',class:(mask&(1<<i))?'on':'',title:name,'aria-pressed':(mask&(1<<i))?'true':'false','data-quick-relay':String(i)},name);box.append(b)})}
async function loadRelayNames(){try{const r=await req('/api/relay-names');if(!r.ok)throw Error();const names=await r.json();RELAY_NAMES=Array.from({length:8},(_,i)=>names[i]||('رله '+(i+1)));$$('#relaynames input').forEach((el,i)=>el.value=RELAY_NAMES[i]);RELAY_NAMES.forEach((name,i)=>{const label=$('#relayLabel'+i);if(label)label.textContent=name});renderQuickRelays()}catch(e){renderQuickRelays()}}
async function loadAlarms(){try{const r=await req('/api/alarms');alOK=r.ok;AL=r.ok?await r.json():[]}catch(e){alOK=false;AL=[]}const b=$('#alban');b.textContent=alOK?'زمان‌بند فعال است.':'خطا در دریافت زمان‌بند';const box=$('#allist');box.replaceChildren();if(!AL.length){box.append(h('div',{class:'empty'},'هنوز زنگی ثبت نشده است.'));return}for(const a of AL){const row=h('div',{class:'item'},h('span',{class:'nm'},`${a.time} — ${a.name}`,h('small',{},`${a.file||'بدون فایل صوتی'} · ${a.schedule||''} · ${a.relayMask?'رله‌ها: '+Array.from({length:8},(_,i)=>(a.relayMask&(1<<i))?'رله '+(i+1):'').filter(Boolean).join('، ')+' تا '+(a.endTime||'—'):'بدون رله'} · تکرار ${a.repeat||1}`)),h('button',{onclick:async()=>{await req('/alarm/toggle',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body:'id='+encodeURIComponent(a.id)});await loadAlarms()}},a.enabled?'خاموش':'روشن'),h('button',{class:'danger',onclick:async()=>{if(confirm('این زنگ حذف شود؟')){await req('/alarm/delete',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body:'id='+encodeURIComponent(a.id)});await loadAlarms()}}},'حذف'));box.append(row)}}
$('#schedule').addEventListener('change',()=>{$('#datefield').hidden=$('#schedule').value!=='once';$('#customdays').hidden=$('#schedule').value!=='custom'});
if($('#clockdt')&&!$('#clockdt').value){const d=new Date();const z=n=>String(n).padStart(2,'0');$('#clockdt').value=d.getFullYear()+'-'+z(d.getMonth()+1)+'-'+z(d.getDate())+'T'+z(d.getHours())+':'+z(d.getMinutes())}
$('#clockform').addEventListener('submit',async e=>{e.preventDefault();const body=new URLSearchParams(new FormData(e.target));try{const r=await req('/clock',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body});if(!r.ok)throw Error();toast('ساعت دستگاه تنظیم شد');await loadTime();await loadAlarms()}catch(_){toast('تنظیم ساعت ناموفق بود',true)}});
$('#relaynames').addEventListener('submit',async e=>{e.preventDefault();const body=new URLSearchParams(new FormData(e.target));try{const r=await req('/relay/names',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body});if(!r.ok)throw Error();toast('نام رله‌ها ذخیره شد')}catch(_){toast('ذخیره نام رله‌ها ناموفق بود',true)}});
$('#alarmform').addEventListener('submit',async e=>{e.preventDefault();const body=new URLSearchParams(new FormData(e.target));try{const r=await req('/alarm/add',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body});if(!r.ok)throw Error();toast('درخواست ذخیره زنگ ارسال شد');await loadAlarms();}catch(_){toast('ذخیره زنگ ناموفق بود',true)}});
async function loadAlarmFiles(){try{const r=await req('/api/mp3');if(!r.ok)throw Error();const files=await r.json(),s=$('#alarmFile');s.replaceChildren(h('option',{value:''},'بدون فایل صوتی'));for(const f of files)s.append(h('option',{value:f},f))}catch(_){$('#alarmFile').replaceChildren(h('option',{value:''},'فهرست فایل ناموفق'))}}
async function renderToday(){await Promise.all([loadTime(),loadAlarms()]);$('#tdate').textContent=tmText();const b=$('#tlist');b.replaceChildren();if(!TM||!alOK){b.append(h('div',{class:'banner'},'برای نمایش برنامه امروز، فریمور باید ساعت واقعی و APIهای /api/time و /api/alarms را ارائه کند. در نسخه فعلی برنامه نمونه ساخته نمی‌شود.'));return}const hm=('0'+TM.h).slice(-2)+':'+('0'+TM.i).slice(-2),ds=`${TM.y}-${('0'+TM.m).slice(-2)}-${('0'+TM.d).slice(-2)}`;const t=AL.filter(a=>a.date?a.date===ds:(Number(a.days||0)&(1<<TM.dow))!==0).sort((a,b)=>a.time.localeCompare(b.time));if(!t.length)b.append(h('div',{class:'empty'},'امروز برنامه‌ای ثبت نشده است.'));t.forEach(a=>b.append(h('div',{class:'item'},h('span',{class:'nm'},`${a.time} — ${a.name}`,h('small',{},a.file||'')),h('span',{class:'pill '+(a.enabled?'ok':'')},a.enabled?(a.time>hm?'فعال':'گذشته'):'غیرفعال'))))}
function renderSettings(){const dl=$('#sinfo');dl.replaceChildren();const row=(k,v)=>dl.append(h('dt',{},k),h('dd',{},v));row('آدرس محلی',location.host||'مستقیم');row('وضعیت اتصال',$('#conn').textContent);row('API وضعیت','/api/status');row('API فهرست فایل','/api/list');row('فهرست فعال',S?S.folder:'—');row('بلندی صدا',S?fa(S.volume)+'٪':'—');row('ساعت',tmText());row('کارت حافظه',S&&S.sdTotal!=null?`${fa(S.sdUsed)} / ${fa(S.sdTotal)} MB`:'نامشخص')}

let seekTimer=null;const seekRequest=async p=>{try{const r=await req('/seek?p='+p);if(!r.ok)throw Error();toast('درخواست جابه‌جایی ارسال شد')}catch(_){toast('جابه‌جایی ناموفق بود؛ فایل ممکن است VBR باشد',true)}};$('#seekbar').addEventListener('change',e=>seekRequest(+e.target.value));$('#homeSeekbar').addEventListener('change',e=>seekRequest(+e.target.value));const SPEED_STEPS=[1,1.5,2,2.5,3];$('#homeSpeed').addEventListener('click',async()=>{const current=Number(S&&S.speed)||1;const next=SPEED_STEPS[(SPEED_STEPS.indexOf(current)+1+SPEED_STEPS.length)%SPEED_STEPS.length];try{const r=await req('/speed?x='+next);if(!r.ok)throw Error();if(S)S.speed=next;$('#homeSpeed').textContent=next+'×';toast('سرعت پخش: '+next+' برابر')}catch(_){toast('تغییر سرعت پخش انجام نشد',true)}});$('#quickRelays').addEventListener('click',async e=>{const b=e.target.closest('button[data-quick-relay]');if(!b||!S)return;const bit=1<<Number(b.dataset.quickRelay),mask=(Number(S.relayMask)||0)^bit,override=(Number(S.manualRelayOverrideMask)||0)|bit;b.disabled=true;try{const r=await req('/relay/manual?mask='+mask+'&override='+override);if(!r.ok)throw Error();S.manualRelayMask=mask;S.manualRelayOverrideMask=override;S.relayMask=mask;renderQuickRelays()}catch(_){toast('تغییر وضعیت رله ناموفق بود',true)}finally{b.disabled=false}});['eqbass','eqmid','eqtreble'].forEach(id=>$('#'+id).addEventListener('input',()=>{$('#eqbv').textContent=(+$('#eqbass').value>0?'+':'')+$('#eqbass').value+' dB';$('#eqmv').textContent=(+$('#eqmid').value>0?'+':'')+$('#eqmid').value+' dB';$('#eqtv').textContent=(+$('#eqtreble').value>0?'+':'')+$('#eqtreble').value+' dB'}));$('#eqapply').addEventListener('click',async()=>{try{const r=await req('/eq?bass='+$('#eqbass').value+'&mid='+$('#eqmid').value+'&treble='+$('#eqtreble').value);if(!r.ok)throw Error();toast('تنظیم اکولایزر در صف اعمال قرار گرفت')}catch(_){toast('اعمال اکولایزر ناموفق بود',true)}});
$('#reset').addEventListener('click',async()=>{if(!confirm('بلندی صدا روی ۲۵٪ و حالت پخش روی «یک‌بار» تنظیم شود؟'))return;await act('/volume?v=25');await act('/mode?m=once')});
function route(){page=(location.hash||'#home').slice(1);if(!$('#'+page))page='home';$$('.pg').forEach(s=>s.classList.toggle('on',s.id===page));$$('#tabs a').forEach(a=>{const on=a.getAttribute('href')==='#'+page;a.classList.toggle('on',on);if(on)a.setAttribute('aria-current','page');else a.removeAttribute('aria-current')});const names={home:'داشبورد',player:'پخش موسیقی',alarms:'زنگ‌ها و برنامه‌ها',files:'مدیریت کارت حافظه',today:'برنامه امروز',settings:'تنظیمات'};$('#pagetitle').textContent=names[page]||names.home;if(page==='home'){loadRelayNames()}else if(page==='alarms'){loadAlarms();loadAlarmFiles();loadTime();loadRelayNames()}else if(page==='player'){loadFiles()}else if(page==='files')loadFiles();else if(page==='today')renderToday();else if(page==='settings'){renderSettings();loadRelayNames()}}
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

  requestedVolumeGain = value / 100.0f;
  volumeChangePending = true;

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
  if (alarmCount >= MAX_ALARMS) { Serial.println("[ALARM] Maximum alarm count reached"); webNotice="Alarm limit reached (24). Delete an old alarm first."; redirectHome(); return; }

  AlarmItem a;
  a.id=nextAlarmId;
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
  a.gain=webServer.arg("alarmGain").toFloat();
  a.enabled=webServer.hasArg("alarmEnabled");
  a.lastFired="";

  if(!validAlarmRecord(a)) { webNotice="برنامه ذخیره نشد؛ ساعت‌ها، فایل صوتی و بازه رله را بررسی کنید.";redirectHome();return; }
  if(a.file.length())
  {
    if(!SD.exists(a.file)){webNotice="فایل صوتی انتخاب‌شده وجود ندارد.";redirectHome();return;}
    File f=SD.open(a.file,FILE_READ); bool isFile=f&&!f.isDirectory();if(f)f.close();
    if(!isFile){webNotice="مسیر انتخاب‌شده فایل MP3 نیست.";redirectHome();return;}
  }
  for(int i=0;i<alarmCount;++i)if(a.file.length()&&alarms[i].file.length()&&alarms[i].enabled&&a.enabled&&schedulesOverlap(a,alarms[i])){Serial.println("[ALARM] Conflict: another enabled alarm has the same time");webNotice="An enabled alarm already uses this time on an overlapping day/date. Change its time or days.";redirectHome();return;}
  if(alarmMutex)xSemaphoreTake(alarmMutex,portMAX_DELAY);
  alarms[alarmCount++]=a;
  if(!saveAlarmsToSD()){--alarmCount;if(alarmMutex)xSemaphoreGive(alarmMutex);Serial.println("[ALARM] Could not save to SD card");webNotice="Could not save the alarm to the SD card. Check the card.";redirectHome();return;}
  if(alarmMutex)xSemaphoreGive(alarmMutex);
  ++nextAlarmId;if(!nextAlarmId)nextAlarmId=1;
  Serial.printf("[ALARM] Added id=%lu at %s\n",(unsigned long)a.id,a.time.c_str());
  webNotice="Alarm saved successfully.";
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


void saveEQSettings(){if(SD.exists("/eq.cfg"))SD.remove("/eq.cfg");File f=SD.open("/eq.cfg",FILE_WRITE);if(!f)return;f.printf("%.1f,%.1f,%.1f\n",eqBass,eqMid,eqTreble);f.close();}
void loadEQSettings(){File f=SD.open("/eq.cfg",FILE_READ);if(!f)return;String line=f.readStringUntil('\n');f.close();int a=line.indexOf(',');int b=line.indexOf(',',a+1);if(a<0||b<0)return;eqBass=constrain(line.substring(0,a).toFloat(),-12.0f,12.0f);eqMid=constrain(line.substring(a+1,b).toFloat(),-12.0f,12.0f);eqTreble=constrain(line.substring(b+1).toFloat(),-12.0f,12.0f);requestedBass=eqBass;requestedMid=eqMid;requestedTreble=eqTreble;}

// Apply EQ settings only in the main loop, like gain changes.
void handleEQ(){
  if(webServer.hasArg("bass")) requestedBass=constrain(webServer.arg("bass").toFloat(),-12.0f,12.0f);
  if(webServer.hasArg("mid")) requestedMid=constrain(webServer.arg("mid").toFloat(),-12.0f,12.0f);
  if(webServer.hasArg("treble")) requestedTreble=constrain(webServer.arg("treble").toFloat(),-12.0f,12.0f);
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
  const float allowed[]={1.0f,1.5f,2.0f,2.5f,3.0f};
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
    ",\"bass\":" + String(eqBass,1) + ",\"mid\":" + String(eqMid,1) + ",\"treble\":" + String(eqTreble,1) +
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

  tft.fillScreen(
    TFT_BLACK
  );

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
  webServer.on("/api/time", HTTP_GET, handleApiTime);
  webServer.on("/api/alarms", HTTP_GET, handleApiAlarms);
  webServer.on("/api/relay-names", HTTP_GET, handleApiRelayNames);
  webServer.on("/api/mp3", HTTP_GET, handleApiMp3);
  webServer.on("/clock", HTTP_POST, handleClockPost);

  // SD-backed routes take the mutex only for the duration of their handler.
  webServer.on("/folder", HTTP_GET, handleFolderLocked);
  webServer.on("/delete", HTTP_GET, handleDeleteLocked);
  webServer.on("/upload", HTTP_POST, handleUploadChunkDone, handleUploadChunk);
  webServer.on("/upload-finish", HTTP_POST, handleUploadFinish);
  webServer.on("/upload-cancel", HTTP_POST, handleUploadCancel);
  webServer.on("/seek", HTTP_GET, handleSeekLocked);
  webServer.on("/api/list", HTTP_GET, handleApiList);
  webServer.on("/relay/names", HTTP_POST, handleRelayNamesPostLocked);
  webServer.on("/download", HTTP_GET, handleDownloadLocked);
  webServer.on("/rename", HTTP_GET, handleRenameLocked);
  webServer.on("/copy", HTTP_GET, handleCopyLocked);
  webServer.on("/move", HTTP_GET, handleMoveLocked);
  webServer.on("/mkdir", HTTP_GET, handleMakeFolderLocked);
  webServer.on("/rmdir", HTTP_GET, handleRemoveFolderLocked);
  webServer.on("/alarm/add", HTTP_POST, handleAlarmAddLocked);
  webServer.on("/alarm/delete", HTTP_POST, handleAlarmDeleteLocked);
  webServer.on("/alarm/toggle", HTTP_POST, handleAlarmToggleLocked);
  webServer.onNotFound(handleNotFound);

  webServer.begin();

  Serial.println(
    "[WEB] Server started"
  );
}


// ==================== TFT MUSIC UI / JOYSTICK ====================
int musicUiSelection = 0;
uint32_t musicUiLastDraw = 0;
uint32_t joyButtonDownAt = 0;
bool joyButtonHandled = false;
uint32_t lastRtcRefresh = 0;
bool musicUiRedrawPending = false;
bool musicUiHomePending = false;

void drawMusicTftScreen(bool force=false) {
  if (!musicUiVisible) return;
  if (!force && millis()-musicUiLastDraw < 1000) return;
  bool fullRedraw = force || musicUiLastDraw == 0;
  musicUiLastDraw=millis();
  if (!fullRedraw) {
    tft.fillRect(8,42,tft.width()-16,25,TFT_BLACK);
    tft.setTextSize(1); tft.setTextColor(TFT_CYAN,TFT_BLACK);
    tft.setCursor(8,42); tft.print("WiFi: "); tft.print(WiFi.softAPIP());
    tft.setCursor(8,56); if(rtcAvailable){DateTime rt=rtc.now();char tb[24];snprintf(tb,sizeof(tb),"%02d:%02d:%02d  %04d/%02d/%02d",rt.hour(),rt.minute(),rt.second(),rt.year(),rt.month(),rt.day());tft.print(tb);}else tft.print("RTC NOT FOUND");
    tft.fillRect(8,84,tft.width()-16,48,TFT_BLACK);
    tft.setTextColor(TFT_WHITE,TFT_BLACK);tft.setTextSize(1);tft.setCursor(8,84);tft.print("NOW PLAYING:");
    tft.setTextSize(2);tft.setTextColor(TFT_YELLOW,TFT_BLACK);tft.setCursor(8,100);String title=getFileName(currentTrack);if(title.length()>24)title=title.substring(0,24);if(!title.length())title="No track selected";tft.print(title);
    tft.setTextSize(1);tft.setTextColor(TFT_GREEN,TFT_BLACK);tft.setCursor(8,130);tft.print(playing?"PLAYING":paused?"PAUSED":"STOPPED");tft.print("   VOL ");tft.print((int)round(volumeGain*100.0f));tft.print("%");
    return;
  }
  tft.fillScreen(TFT_BLACK);
  tft.fillRect(0,0,tft.width(),34,TFT_DARKCYAN);
  tft.setTextColor(TFT_WHITE,TFT_DARKCYAN); tft.setTextSize(2); tft.setCursor(8,8); tft.print("MUSIC CENTER");
  tft.setTextSize(1); tft.setTextColor(TFT_CYAN,TFT_BLACK);
  tft.setCursor(8,42); tft.print("WiFi: "); tft.print(WiFi.softAPIP());
  tft.setCursor(8,56); tft.print("RTC: ");
  if (rtcAvailable) { DateTime now=rtc.now(); char tb[24]; snprintf(tb,sizeof(tb),"%02d:%02d:%02d  %04d/%02d/%02d",now.hour(),now.minute(),now.second(),now.year(),now.month(),now.day()); tft.print(tb); }
  else tft.print("RTC NOT FOUND");
  tft.drawFastHLine(8,74,tft.width()-16,TFT_DARKGREY);
  tft.setTextColor(TFT_WHITE,TFT_BLACK); tft.setTextSize(1); tft.setCursor(8,84); tft.print("NOW PLAYING:");
  tft.setTextSize(2); tft.setTextColor(TFT_YELLOW,TFT_BLACK); tft.setCursor(8,100);
  String title=getFileName(currentTrack); if(title.length()>24)title=title.substring(0,24); if(!title.length())title="No track selected"; tft.print(title);
  tft.setTextSize(1); tft.setTextColor(TFT_GREEN,TFT_BLACK); tft.setCursor(8,130);
  tft.print(playing?"PLAYING":paused?"PAUSED":"STOPPED"); tft.print("   VOL "); tft.print((int)round(volumeGain*100.0f)); tft.print("%");
  tft.setCursor(8,148); tft.setTextColor(TFT_CYAN,TFT_BLACK); tft.print("SELECTED TRACK:");
  int rows=4; int start=max(0,min(musicUiSelection-1,playlistCount-rows));
  for(int r=0;r<rows;r++){
    int idx=start+r; int y=164+r*19; if(idx>=playlistCount)break;
    bool sel=idx==musicUiSelection;
    if(sel)tft.fillRoundRect(5,y-2,tft.width()-10,17,3,TFT_DARKGREEN);
    tft.setTextColor(sel?TFT_WHITE:TFT_LIGHTGREY,sel?TFT_DARKGREEN:TFT_BLACK);
    tft.setCursor(10,y); String n=getFileName(playlist[idx]); if(n.length()>32)n=n.substring(0,32); tft.print(sel?"> ":"  "); tft.print(n);
  }
  tft.drawFastHLine(8,tft.height()-34,tft.width()-16,TFT_DARKGREY);
  tft.setTextColor(TFT_WHITE,TFT_BLACK); tft.setCursor(8,tft.height()-24); tft.print("UP/DOWN: TRACK  LEFT/RIGHT: VOL  CLICK: PLAY");
  tft.setCursor(8,tft.height()-12); tft.setTextColor(TFT_ORANGE,TFT_BLACK); tft.print("HOLD SWITCH: EXIT MUSIC MENU");
}

void closeMusicTftMenu(){
  musicUiVisible=false;
  musicUiHomePending=true;
  musicUiRedrawPending=false;
}

void serviceTftUi()
{
  // عملیات SPI نمایشگر بیرون از قفل SD اجرا می‌شود تا decoder منتظر رسم TFT نماند.
  if (musicUiHomePending)
  {
    musicUiHomePending=false;
    tft.fillScreen(TFT_BLACK);
    tft.setTextColor(TFT_WHITE,TFT_BLACK);
    tft.setTextDatum(MC_DATUM);
    tft.drawString("PADHANIS AUDIO",tft.width()/2,tft.height()/2,2);
    tft.setTextDatum(TL_DATUM);
    return;
  }
  if (musicUiRedrawPending)
  {
    musicUiRedrawPending=false;
    drawMusicTftScreen(true);
    return;
  }
  if (musicUiVisible) drawMusicTftScreen(false);
}

void initializeAudioSubsystem(){
  Wire.begin(RTC_SDA,RTC_SCL);
  rtcAvailable=rtc.begin();
  if(rtcAvailable){
    Serial.println("[RTC] DS3231 detected");
    if(!rtc.lostPower()) { DateTime rt=rtc.now(); setSystemClockFromDateTime(rt); clockValid=true; }
    else {clockValid=false; Serial.println("[RTC] Lost power; set date/time from Music tab");}
  } else {clockValid=false;Serial.println("[RTC] DS3231 not detected; browser time is temporary");}
  if(!sdReady){Serial.println("[AUDIO] SD unavailable; player disabled");}
  else {loadAlarmsFromSD();loadEQSettings();}
#if JOY_ENABLED
  pinMode(JOY_SW_PIN,INPUT_PULLUP); analogReadResolution(12); delay(60);
  uint32_t sx=0,sy=0; for(int i=0;i<24;i++){sx+=analogRead(JOY_X_PIN);sy+=analogRead(JOY_Y_PIN);delay(2);} joyCenterX=sx/24;joyCenterY=sy/24;
  Serial.printf("[JOY] Calibrated X=%d Y=%d\n",joyCenterX,joyCenterY);
#endif
  currentFolder="/";
  if(sdReady)
  {
    buildPlaylist();
    rebuildMp3PathsCache();
  }
  if(playlistCount>0) currentIndex=0;
  Serial.printf("[AUDIO] I2S pins BCLK=%d LRC=%d DOUT=%d | %d MP3 files\n",I2S_BCLK,I2S_LRC,I2S_DOUT,playlistCount);
}

void togglePlayPause()
{
  AudioCommand c={}; c.type=AC_TOGGLE;
  if(!queueAudioCommand(c)) Serial.println("[JOY] Audio command queue full");
}

void processJoystick(){
#if JOY_ENABLED
  uint32_t now=millis();
  if(now-joyLastActionMs<30)return; joyLastActionMs=now;
  int32_t sx=0,sy=0; for(int i=0;i<4;i++){sx+=analogRead(JOY_X_PIN);sy+=analogRead(JOY_Y_PIN);}
  int x=sx/4,y=sy/4,dx=x-joyCenterX,dy=y-joyCenterY,ax=abs(dx),ay=abs(dy);
  int dir=0; if(ax>=JOY_ACTIVATE_DELTA||ay>=JOY_ACTIVATE_DELTA){ if(ax>=JOY_ACTIVATE_DELTA&&(ay<JOY_ACTIVATE_DELTA||ax>=ay))dir=dx<0?-1:1; else dir=dy<0?2:3; }
  bool neutral=ax<=JOY_RELEASE_DELTA&&ay<=JOY_RELEASE_DELTA;
  if(neutral){if(!joyNeutralSinceMs)joyNeutralSinceMs=now;if(now-joyNeutralSinceMs>=JOY_NEUTRAL_STABLE_MS){joyLastDirection=0;joyCandidateDirection=0;joyCandidateSinceMs=0;}}
  else joyNeutralSinceMs=0;
  if(dir && joyLastDirection==0){if(dir!=joyCandidateDirection){joyCandidateDirection=dir;joyCandidateSinceMs=now;}else if(now-joyCandidateSinceMs>=JOY_DIRECTION_STABLE_MS){joyLastDirection=dir;joyCandidateDirection=0;joyCandidateSinceMs=0;
    if(musicUiVisible){
      // While the TFT music menu is open, vertical movement navigates tracks.
      if(dir==2 && playlistCount>0) musicUiSelection=(musicUiSelection-1+playlistCount)%playlistCount;
      else if(dir==3 && playlistCount>0) musicUiSelection=(musicUiSelection+1)%playlistCount;
      else if(dir==-1 && playlistCount>0){AudioCommand c={};c.type=AC_PREVIOUS;queueAudioCommand(c);}
      else if(dir==1 && playlistCount>0){AudioCommand c={};c.type=AC_NEXT;queueAudioCommand(c);}
      musicUiRedrawPending=true;
      joyVolumeHoldSinceMs=0;
      joyVolumeRepeatMs=0;
    }else{
      // Up increases and down decreases volume; left/right change tracks.
      if(dir==2 || dir==3){
        joyVolumeHoldSinceMs=now;
        joyVolumeRepeatMs=0;

        // یک حرکت کوتاه یک پله صدا را تغییر می‌دهد؛ با نگه‌داشتن،
        // بخش تکرار پایین‌تر پس از تأخیر شروع به تغییر پیوسته می‌کند.
        float base = volumeChangePending ? requestedVolumeGain : volumeGain;
        const float delta = (dir==2) ? JOY_VOLUME_STEP : -JOY_VOLUME_STEP;
        requestedVolumeGain = constrain(base + delta, 0.0f, 1.2f);
        volumeChangePending = true;
      }
      else if(dir==-1){AudioCommand c={};c.type=AC_PREVIOUS;queueAudioCommand(c);}
      else if(dir==1){AudioCommand c={};c.type=AC_NEXT;queueAudioCommand(c);}
    }
    Serial.printf("[JOY] dir=%d x=%d y=%d\n",dir,x,y);
  }} else if(!dir){joyCandidateDirection=0;joyCandidateSinceMs=0;}

  // تغییر صدا با نگه‌داشتن جهت عمودی؛ افزایش و کاهش دقیقاً رفتار یکسان دارند.
  // از جهت پایدارشده استفاده می‌کنیم تا لرزش جزئی محور باعث تکرار اشتباه نشود.
  if(!musicUiVisible && (joyLastDirection==2 || joyLastDirection==3) &&
     dir==joyLastDirection)
  {
    if(!joyVolumeHoldSinceMs)
    {
      joyVolumeHoldSinceMs=now;
      joyVolumeRepeatMs=0;
    }

    if(now-joyVolumeHoldSinceMs>=JOY_VOLUME_HOLD_DELAY_MS &&
       (!joyVolumeRepeatMs || now-joyVolumeRepeatMs>=JOY_VOLUME_REPEAT_MS))
    {
      float base = volumeChangePending ? requestedVolumeGain : volumeGain;
      const float delta = (joyLastDirection==2) ? JOY_VOLUME_STEP : -JOY_VOLUME_STEP;
      requestedVolumeGain = constrain(base + delta, 0.0f, 1.2f);
      volumeChangePending = true;
      joyVolumeRepeatMs=now;
    }
  }

  // با رهاکردن جوی‌استیک، تکرار فوراً متوقف می‌شود.
  if(!dir && neutral)
  {
    joyVolumeHoldSinceMs=0;
    joyVolumeRepeatMs=0;
  }

  bool swDown=digitalRead(JOY_SW_PIN)==LOW;
  if(swDown&&!joySwitchWasDown){joyButtonDownAt=now;joyButtonHandled=false;}
  if(swDown&&!joyButtonHandled&&now-joyButtonDownAt>=850){joyButtonHandled=true; if(musicUiVisible){closeMusicTftMenu();Serial.println("[JOY] Music menu closed");}else{musicUiVisible=true;if(currentIndex<0&&playlistCount>0)currentIndex=0;musicUiSelection=max(0,currentIndex);musicUiRedrawPending=true;Serial.println("[JOY] Music menu opened");}}
  if(!swDown&&joySwitchWasDown&&!joyButtonHandled&&now-joyButtonDownAt>35){
    if(musicUiVisible && musicUiSelection>=0 && musicUiSelection<playlistCount){
      if(currentIndex!=musicUiSelection || currentTrack!=playlist[musicUiSelection]){AudioCommand c={};c.type=AC_PLAY_INDEX;c.value=musicUiSelection;queueAudioCommand(c);}
      else togglePlayPause();
      musicUiRedrawPending=true;
    } else togglePlayPause();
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
      case AC_SEEK:
        if(c.path[0]) startTrack(String(c.path),c.bytePosition);
        break;
      case AC_TOGGLE:
        if(playing&&mp3){if(audioOutput)audioOutput->stop();paused=true;playing=false;}
        else if(paused){if(audioOutput&&audioOutput->begin()){paused=false;playing=true;}}
        else if(currentIndex>=0&&currentIndex<playlistCount)playCurrent();
        break;
      case AC_ALARM:
        if(uploadActive || !safePath(String(c.path)) || !isMP3(String(c.path)) || !SD.exists(String(c.path))) break;
        volumeBeforeAlarm=volumeGain;volumeGain=constrain(c.gain,0.0f,1.2f);alarmPlaybackPath=String(c.path);
        alarmRepeatsRemaining=c.repeats;activeAlarmId=(uint32_t)c.value;alarmPlaybackActive=true;
        Serial.printf("[ALARM] Firing id=%lu repeat=%u gain=%.2f\n",(unsigned long)activeAlarmId,(unsigned)alarmRepeatsRemaining,volumeGain);
        if(!startTrack(alarmPlaybackPath)){alarmPlaybackActive=false;alarmRepeatsRemaining=0;activeAlarmId=0;volumeGain=volumeBeforeAlarm;}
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
  if(volumeChangePending){volumeGain=requestedVolumeGain;if(audioOutput)audioOutput->SetGain(volumeGain);volumeChangePending=false;}
  if(playbackSpeedChangePending){
    if(playing&&!paused){seekBaseMs+=(uint32_t)((millis()-trackStartedMs)*playbackSpeed);trackStartedMs=millis();}
    playbackSpeed=requestedPlaybackSpeed;
    if(audioOutput)audioOutput->SetPlaybackSpeed(playbackSpeed);
    playbackSpeedChangePending=false;
  }
  if(eqChangePending){eqBass=requestedBass;eqMid=requestedMid;eqTreble=requestedTreble;if(audioOutput)audioOutput->SetEQ(eqBass,eqMid,eqTreble);eqChangePending=false;saveEQSettings();}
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
    webServer.handleClient();
    vTaskDelay(pdMS_TO_TICKS(1));
  }
}

void controlTask(void* parameter)
{
  for(;;)
  {
    // فقط در صورت شکست ساخت Web Task، وب‌سرور موقتاً از این Task سرویس می‌گیرد.
    if(!webTaskHandle) webServer.handleClient();

    // منطق جوی‌استیک به playlist دسترسی دارد؛ فقط بخش کوتاه پردازش
    // زیر قفل است. رسم TFT بعد از آزاد شدن قفل انجام می‌شود.
    if(sdMutex)xSemaphoreTake(sdMutex,portMAX_DELAY);
    processJoystick();
    checkAlarms();
    if(sdMutex)xSemaphoreGive(sdMutex);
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
  if(!audioCommandQueue||!audioCommandAck||!sdMutex) Serial.println("[RTOS] ERROR: audio queue/SD mutex allocation failed");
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

  WiFi.mode(WIFI_AP);
  WiFi.setSleep(false);

  bool apStarted = WiFi.softAP(AP_SSID, AP_PASS, 6, false, 4);

  if (apStarted)
  {
    Serial.println(
      "[WIFI] AP started"
    );

    Serial.print(
      "[WIFI] SSID: "
    );

    Serial.println(
      AP_SSID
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
