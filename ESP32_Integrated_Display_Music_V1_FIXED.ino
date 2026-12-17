#include <Arduino.h>
#include <WiFi.h>
#include <WebServer.h>
#include <SPI.h>
#include <SD.h>
#include <TFT_eSPI.h>
#include <TJpg_Decoder.h>

#include <Wire.h>
#include <RTClib.h>
#include <time.h>
#include <sys/time.h>
#include "AudioFileSourceSD.h"
#include "AudioGeneratorMP3.h"
#include "AudioOutputI2S.h"

// Forward declaration required by Arduino IDE auto-generated prototypes.
struct AlarmItem;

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
// SD CARD - SAME, PREVIOUSLY TESTED WIRING
// ============================================================
#define SD_CS    5
#define SD_SCK   18
#define SD_MISO  19
#define SD_MOSI  23

bool sdReady = false;
bool musicUiVisible = false;
File uploadFile;
String savedAssetPath = "";
uint32_t assetCounter = 1;
bool sdWriteError = false;
const char* EDITOR_ROOT = "/ESP32_EDITOR";
const char* ASSET_DIR = "/ESP32_EDITOR/ASSETS";

// ============================================================
// JPEG RAM BUFFER
// RAM is used for immediate TFT decoding; full images are also
// streamed to SD so they remain available after power-off.
// ============================================================

#define MAX_JPEG_SIZE (512UL * 1024UL)
#define JPEG_HEAP_RESERVE (32UL * 1024UL)

uint8_t* jpgBuffer = nullptr;
size_t jpgSize = 0;
size_t jpgCapacity = 0;
bool uploadBufferError = false;

// ============================================================
// TFT JPEG CALLBACK
// ============================================================

bool tftOutput(
  int16_t x,
  int16_t y,
  uint16_t w,
  uint16_t h,
  uint16_t* bitmap
)
{
  if (x >= tft.width() || y >= tft.height())
    return false;

  tft.pushImage(
    x,
    y,
    w,
    h,
    bitmap
  );

  return true;
}

// Partial JPEG placement: the browser sends only the animated dirty rectangle.
// The TFT is NOT cleared for these updates.

bool drawRamJpegAt(int16_t x, int16_t y)
{
  musicUiVisible = false;
  if (jpgBuffer == nullptr || jpgSize == 0) return false;
  uint16_t w = 0, h = 0;
  if (TJpgDec.getJpgSize(&w, &h, jpgBuffer, jpgSize) != JDR_OK) return false;
  if (x < 0 || y < 0 || x >= tft.width() || y >= tft.height()) return false;
  if (x + w > tft.width() || y + h > tft.height()) return false;
  return TJpgDec.drawJpg(x, y, jpgBuffer, jpgSize) == JDR_OK;
}

// ============================================================
// STORAGE INITIALIZATION
// ============================================================
void setupStorage()
{
  Serial.println("[SD] Initializing using the proven SPI pinout...");
  SPI.begin(SD_SCK, SD_MISO, SD_MOSI, SD_CS);

  if (!SD.begin(SD_CS, SPI))
  {
    sdReady = false;
    Serial.println("[SD] ERROR: card mount failed. Image upload to TFT remains available, but saving is disabled.");
    return;
  }

  uint8_t cardType = SD.cardType();
  if (cardType == CARD_NONE)
  {
    sdReady = false;
    Serial.println("[SD] No card detected.");
    return;
  }

  if (!SD.exists(EDITOR_ROOT) && !SD.mkdir(EDITOR_ROOT))
    Serial.println("[SD] Could not create editor root directory.");
  if (!SD.exists(ASSET_DIR) && !SD.mkdir(ASSET_DIR))
    Serial.println("[SD] Could not create assets directory.");
  if (!SD.exists("/ESP32_EDITOR/SCENES")) SD.mkdir("/ESP32_EDITOR/SCENES");
  if (!SD.exists("/ESP32_EDITOR/FONTS")) SD.mkdir("/ESP32_EDITOR/FONTS");
  if (!SD.exists("/ESP32_EDITOR/VIDEOS")) SD.mkdir("/ESP32_EDITOR/VIDEOS");
  if (!SD.exists("/ESP32_EDITOR/SYSTEM")) SD.mkdir("/ESP32_EDITOR/SYSTEM");

  sdReady = true;
  uint64_t cardSizeMB = SD.cardSize() / (1024ULL * 1024ULL);
  uint64_t usedBytes = SD.usedBytes();
  Serial.printf("[SD] READY | card: %llu MB | used: %llu KB\n",
                (unsigned long long)cardSizeMB,
                (unsigned long long)(usedBytes / 1024ULL));
  Serial.println("[SD] Directories: ASSETS, SCENES, FONTS, VIDEOS, SYSTEM");
}

String createAssetFilename()
{
  char path[64];
  do
  {
    snprintf(path, sizeof(path), "/ESP32_EDITOR/ASSETS/IMG_%06lu.jpg",
             (unsigned long)assetCounter++);
  }
  while (SD.exists(path) && assetCounter < 1000000UL);
  return String(path);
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
  void SetEQ(float b, float m, float t) { bass=b; mid=m; treble=t; gb=powf(10.0f,b/20.0f)-1.0f; gm=powf(10.0f,m/20.0f)-1.0f; gt=powf(10.0f,t/20.0f)-1.0f; }
  bool ConsumeSample(int16_t sample[2]) override {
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
    return AudioOutputI2S::ConsumeSample(sample);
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
#define JOY_SW_PIN 33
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
int joyLastDirection=0, joyCandidateDirection=0;
bool joySwitchWasDown=false;


// ============================================================
// AUDIO SETTINGS
// ============================================================

// 0.25 = 25%
// 1.00 = 100%
// 2.00 = 200%
// 3.00 = 300%

float volumeGain = 0.25f;
volatile bool volumeChangePending = false;
float requestedVolumeGain = 0.25f;

// ============================================================
// PLAYLIST
// ============================================================

#define MAX_PLAYLIST 100

String playlist[MAX_PLAYLIST];
int playlistCount = 0;
int currentIndex = -1;

String currentFolder = "/";

// ============================================================
// PLAYER STATE
// ============================================================

bool playing = false;
bool paused = false;
bool uploadActive = false;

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
};

AlarmItem alarms[MAX_ALARMS];
int alarmCount = 0;
uint32_t nextAlarmId = 1;
bool alarmPlaybackActive = false;
String alarmPlaybackPath = "";
uint8_t alarmRepeatsRemaining = 0;
float volumeBeforeAlarm = 0.25f;
uint32_t activeAlarmId = 0;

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
  if (!safePath(a.file) || !isMP3(a.file)) return false;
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
    String v[10]; if(splitPipeFields(line,v,10)!=10) continue;
    AlarmItem a;
    a.id=(uint32_t)strtoul(v[0].c_str(),nullptr,10); a.name=decodeStorageField(v[1]);
    a.time=decodeStorageField(v[2]); a.file=decodeStorageField(v[3]); a.daysMask=(uint8_t)v[4].toInt();
    a.date=decodeStorageField(v[5]); a.repeatCount=(uint8_t)v[6].toInt(); a.gain=v[7].toFloat();
    a.enabled=(v[8]=="1"); a.lastFired=decodeStorageField(v[9]);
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
    f.print((int)a.repeatCount);f.print('|');f.print(String(a.gain,3));f.print('|');f.print(a.enabled?'1':'0');f.print('|');f.println(encodeStorageField(a.lastFired));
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

void startAlarmPlayback(const AlarmItem& a)
{
  if(uploadActive||!safePath(a.file)||!isMP3(a.file)||!SD.exists(a.file)){Serial.printf("[ALARM] Missing audio for alarm %lu\n",(unsigned long)a.id);return;}
  volumeBeforeAlarm=volumeGain;volumeGain=a.gain;alarmPlaybackPath=a.file;alarmRepeatsRemaining=a.repeatCount;activeAlarmId=a.id;alarmPlaybackActive=true;
  Serial.printf("[ALARM] Firing id=%lu name=%s repeat=%u gain=%.2f\n",(unsigned long)a.id,a.name.c_str(),a.repeatCount,a.gain);
  if(!startTrack(alarmPlaybackPath)){alarmPlaybackActive=false;alarmRepeatsRemaining=0;activeAlarmId=0;volumeGain=volumeBeforeAlarm;Serial.println("[ALARM] Could not start audio");}
}

void checkAlarms()
{
  if(!clockValid||uploadActive||millis()-lastAlarmPollMs<250)return;
  lastAlarmPollMs=millis(); struct tm t; if(!getClockFields(t))return;
  String key=currentMinuteKey(t); if(key==lastSchedulerMinute)return; lastSchedulerMinute=key;
  String today=dateKey(t.tm_year+1900,t.tm_mon+1,t.tm_mday),hhmm=key.substring(11,16); int dow=(t.tm_wday+1)%7;
  for(int i=0;i<alarmCount;++i)
  {
    AlarmItem& a=alarms[i]; if(!a.enabled||a.time!=hhmm||a.lastFired==key)continue;
    bool match=a.date.length()?(a.date==today):((a.daysMask&(1U<<dow))!=0); if(!match)continue;
    a.lastFired=key; if(a.date.length())a.enabled=false;
    if(!saveAlarmsToSD())Serial.println("[ALARM] Warning: could not save firing marker");
    startAlarmPlayback(a); break;
  }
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

    return;
  }

  if (!dir.isDirectory())
  {
    dir.close();

    Serial.print("[PLAYLIST] NOT DIRECTORY: ");
    Serial.println(currentFolder);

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
    currentIndex = 0;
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
:focus-visible{outline:2px solid var(--cyan);outline-offset:3px}button:active:not(:disabled){transform:translateY(1px)}button:focus-visible,a:focus-visible,input:focus-visible,select:focus-visible{outline-offset:3px}button,input,select{font:inherit}button{color:var(--text);background:rgba(255,255,255,.07);border:1px solid var(--border);border-radius:13px;padding:9px 13px;min-height:42px;cursor:pointer;transition:border-color .15s,background .15s}button:hover:not(:disabled){border-color:var(--cyan)}button:disabled{opacity:.45;cursor:not-allowed}a{color:inherit}.app{display:grid;min-height:100vh}.nav{position:fixed;bottom:0;inset-inline:0;z-index:5;background:rgba(5,11,31,.95);backdrop-filter:blur(14px);border-top:1px solid var(--border);padding:8px 5px calc(8px + env(safe-area-inset-bottom))}.brand{display:none}#tabs{display:flex;gap:3px}#tabs a{flex:1;display:flex;flex-direction:column;align-items:center;justify-content:center;gap:2px;padding:7px 2px;min-height:58px;color:var(--muted);text-decoration:none;font-size:10.5px;text-align:center;line-height:1.3;border-radius:12px}#tabs a i{font-style:normal;font-size:20px}#tabs a.on{color:var(--cyan);background:rgba(34,211,238,.10)}.navfoot{display:none}main{width:100%;max-width:1000px;margin:auto;padding:18px 14px 100px}.top{display:flex;align-items:center;justify-content:space-between;gap:12px;margin:2px 0 18px}.top h1{margin:0;font-size:clamp(20px,4vw,28px);letter-spacing:-.3px}.top p{margin:3px 0 0;color:var(--muted);font-size:13px}.pill{display:inline-flex;align-items:center;gap:6px;padding:4px 11px;border-radius:99px;font-size:12px;background:rgba(255,255,255,.08);color:var(--muted);white-space:nowrap}.pill:before{content:"";width:7px;height:7px;border-radius:50%;background:currentColor}.pill.ok{background:rgba(52,211,153,.14);color:var(--ok)}.pill.bad{background:rgba(255,107,129,.14);color:var(--bad)}.pg{display:none}.pg.on{display:block;animation:appear .18s ease-out}@keyframes appear{from{opacity:.65;transform:translateY(3px)}to{opacity:1;transform:none}}.card{background:var(--panel);border:1px solid var(--border);border-radius:20px;padding:18px;margin-bottom:14px;backdrop-filter:blur(12px);box-shadow:var(--shadow);min-width:0}.card h2,.card h3{margin:0 0 12px;font-size:16px}.muted,.note{color:var(--muted)}.note{font-size:12.5px;margin:8px 0}.small{font-size:12px}.split{display:grid;grid-template-columns:1fr;gap:14px}.player{text-align:center}.eyebrow{font-size:11px;color:var(--cyan);letter-spacing:1px}.art{width:90px;height:90px;margin:10px auto 12px;border-radius:50%;display:grid;place-items:center;font-size:40px;background:conic-gradient(from 200deg,var(--cyan),var(--magenta),var(--cyan));color:#050b1f;box-shadow:0 0 35px rgba(34,211,238,.13)}.trk{font-size:18px;font-weight:700;word-break:break-word;direction:auto;min-height:30px}.state{font-size:12px;color:var(--muted);margin-top:3px}.ctl{direction:ltr;display:flex;justify-content:center;align-items:center;gap:9px;margin:17px 0 8px}.ctl button{width:48px;height:48px;border-radius:50%;padding:0;font-size:20px}.ctl .main{width:62px;height:62px;background:linear-gradient(135deg,var(--cyan),#3b82f6);color:#04101f;border:0;font-size:24px}.modes{display:flex;flex-wrap:wrap;gap:7px;justify-content:center;margin:12px 0}.modes button{font-size:12px;padding:7px 10px;min-height:36px}.modes button.on,.primary{background:linear-gradient(135deg,#0891b2,#7c3aed);border-color:transparent}.volhead{display:flex;align-items:center;justify-content:space-between;gap:10px;margin-top:15px;font-size:13px}.volhead strong{color:var(--cyan);direction:ltr}input[type=range]{direction:ltr;width:100%;accent-color:var(--cyan);height:30px;margin:3px 0}.hint{font-size:11px;color:var(--muted);text-align:right}.sys{display:grid;grid-template-columns:auto minmax(0,1fr);gap:9px 14px;margin:0;font-size:13px}.sys dt{color:var(--muted)}.sys dd{margin:0;word-break:break-word;text-align:left;direction:auto}.banner{padding:13px;border-radius:14px;margin-bottom:14px;border:1px solid var(--magenta);background:rgba(217,70,239,.09);font-size:13px}.banner code,.note code{direction:ltr;unicode-bidi:isolate;font-size:12px}.sectionhead{display:flex;align-items:center;justify-content:space-between;gap:12px;margin-bottom:12px}.sectionhead h2{margin:0}.crumbs{display:flex;flex-wrap:wrap;align-items:center;gap:6px;margin:10px 0}.crumbs button{font-size:12px;min-height:34px;padding:5px 10px}.list{display:grid;gap:7px}.item{display:flex;align-items:center;gap:8px;padding:10px;border-radius:14px;background:rgba(255,255,255,.045);border:1px solid rgba(90,140,255,.1);min-width:0}.item .nm{flex:1;min-width:0;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}.item small{display:block;color:var(--muted);white-space:normal;font-size:11px}.item button{min-width:40px;padding:5px 10px;min-height:38px}.danger{color:var(--bad)}.empty{padding:18px;text-align:center;border:1px dashed var(--border);border-radius:15px;color:var(--muted);font-size:13px}.formrow{display:grid;grid-template-columns:1fr;gap:10px}.field label{display:block;color:var(--muted);font-size:12px;margin-bottom:4px}.field input,.field select{width:100%;padding:10px 12px;margin:0;color:var(--text);background:rgba(2,8,28,.65);border:1px solid var(--border);border-radius:12px;min-height:44px}.field input[type=file]{padding:8px}.uploadbtn{width:100%;margin-top:9px;background:linear-gradient(135deg,#0891b2,#7c3aed);border:0}.progress{width:100%;height:10px;margin:10px 0;accent-color:var(--cyan)}.todo{display:flex;flex-wrap:wrap;gap:8px}.todo span{padding:5px 10px;border:1px dashed var(--magenta);border-radius:99px;font-size:12px;color:#f0abfc}.settingrow{display:flex;align-items:flex-start;justify-content:space-between;gap:12px;padding:12px 0;border-bottom:1px solid rgba(90,140,255,.12)}.settingrow:last-child{border-bottom:0}.settingrow span:first-child{color:var(--muted)}#toasts{position:fixed;top:10px;inset-inline:10px;z-index:9;display:grid;gap:6px;pointer-events:none}.toast{background:#0b1b3d;border:1px solid var(--cyan);border-radius:12px;padding:10px 14px;max-width:440px;margin:auto;box-shadow:var(--shadow);font-size:13px}.toast.bad{border-color:var(--bad)}.footnote{text-align:center;color:var(--muted);font-size:11px;margin:22px 0 0}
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
        <div class="volhead"><label for="vol">بلندی صدا</label><strong id="vv">—</strong></div>
        <input id="vol" type="range" min="0" max="300" step="5" value="25" aria-label="بلندی صدا">
        <div class="hint">مقادیر بالاتر از ۱۰۰٪ ممکن است باعث اعوجاج صدا شوند.</div>
      </article>
      <article class="card"><h2>وضعیت سیستم</h2><dl id="sys" class="sys"><dt>اتصال</dt><dd>در حال بررسی</dd></dl><p class="note">این اطلاعات از فریمور ESP32 دریافت می‌شود. امکاناتی که فریمور ندارد، به‌صورت قابلیت فعال نمایش داده نمی‌شوند.</p></article>
    </div>
    <article class="card"><h2>دسترسی سریع</h2><div class="modes" style="justify-content:flex-start"><button class="primary" onclick="location.hash='#files'">باز کردن کارت حافظه</button><button onclick="location.hash='#settings'">مشاهده تنظیمات</button></div><p class="note">برای کارکرد این صفحه، به شبکه Wi-Fi خود ESP32 وصل شوید و آدرس محلی دستگاه را در مرورگر باز کنید.</p></article>
  </section>
  <section id="player" class="pg">
    <article class="card player"><div class="eyebrow">NOW PLAYING</div><div class="art" aria-hidden="true">♫</div><div id="ptrk" class="trk">موسیقی انتخاب نشده</div><div id="pst" class="state">آماده پخش</div><div class="ctl"><button data-a="/prev" title="موسیقی قبلی">⏮</button><button data-a="/play" class="main" title="پخش / ادامه">▶</button><button data-a="/stop" title="توقف از ابتدا">■</button><button data-a="/next" title="موسیقی بعدی">⏭</button></div><div class="volhead"><label for="seekbar">زمان موسیقی</label><strong id="ptime">00:00 / 00:00</strong></div><input id="seekbar" type="range" min="0" max="100" step="1" value="0" aria-label="جابه‌جایی در موسیقی"><div class="volhead"><label for="pvol">صدای خروجی (۰ تا ۳۰۰٪)</label><strong id="pvv">—</strong></div><input id="pvol" type="range" min="0" max="300" step="5" value="25"><p class="note">برای جلوگیری از تقه و لگ، تغییر صدا پس از رسیدن درخواست به فریمور اعمال می‌شود. بالاتر از ۱۰۰٪ ممکن است اعوجاج ایجاد کند.</p></article>
    <article class="card"><h2>اکولایزر سه‌باند</h2><p class="note">تنظیم صدا در مسیر PCM اعمال می‌شود؛ محدوده هر باند از ‎−۱۲ تا ‎+۱۲ دسی‌بل است.</p><div class="volhead"><label for="eqbass">Bass</label><strong id="eqbv">0 dB</strong></div><input id="eqbass" type="range" min="-12" max="12" value="0" step="1"><div class="volhead"><label for="eqmid">Mid</label><strong id="eqmv">0 dB</strong></div><input id="eqmid" type="range" min="-12" max="12" value="0" step="1"><div class="volhead"><label for="eqtreble">Treble</label><strong id="eqtv">0 dB</strong></div><input id="eqtreble" type="range" min="-12" max="12" value="0" step="1"><button id="eqapply" class="primary">اعمال اکولایزر</button></article>
    <article class="card"><div class="sectionhead"><h2>انتخاب موسیقی</h2><button onclick="location.hash='#files'">مرور پوشه‌ها</button></div><div id="playerlist" class="list"><div class="empty">برای انتخاب موسیقی، کارت حافظه را باز کنید.</div></div></article>
  </section>
  <section id="alarms" class="pg">
    <article class="card"><h2>ساعت دستگاه</h2><div id="alban" class="banner">در حال بررسی ساعت…</div><form id="clockform" class="formrow"><div class="field full"><label for="clockdt">تاریخ و ساعت</label><input id="clockdt" name="dt" type="datetime-local" required></div><button class="primary" type="submit">تنظیم ساعت دستگاه</button></form><p class="note">برای حفظ ساعت پس از قطع برق، ماژول DS3231 باید نصب باشد.</p></article>
    <article class="card"><h2>افزودن زنگ</h2><form id="alarmform" class="formrow"><div class="field"><label>نام زنگ</label><input name="alarmName" maxlength="48" value="زنگ جدید" required></div><div class="field"><label>ساعت</label><input name="alarmTime" type="time" required></div><div class="field"><label>موسیقی</label><select id="alarmFile" name="alarmFile" required><option value="">در حال بارگذاری فایل‌ها…</option></select></div><div class="field"><label>الگو</label><select name="schedule" id="schedule"><option value="daily">هر روز</option><option value="workdays">شنبه تا چهارشنبه</option><option value="weekend">پنجشنبه و جمعه</option><option value="custom">روزهای انتخابی</option><option value="once">یک‌بار در تاریخ مشخص</option></select></div><div class="field" id="datefield" hidden><label>تاریخ زنگ یک‌باره</label><input name="alarmDate" type="date"></div><div class="field"><label>تعداد پخش (۱ تا ۲۰)</label><input name="alarmRepeat" type="number" min="1" max="20" value="1" required></div><div class="field"><label>صدای زنگ (۰ تا ۳۰۰٪)</label><input name="alarmGain" type="number" min="0" max="3" step="0.05" value="0.5" required></div><div class="field"><label><input name="alarmEnabled" type="checkbox" checked> فعال باشد</label></div><div id="customdays" class="field full" hidden><label>روزهای هفته (شنبه تا جمعه)</label><div class="modes"><label><input type="checkbox" name="d0" checked> ش</label><label><input type="checkbox" name="d1" checked> ی</label><label><input type="checkbox" name="d2" checked> د</label><label><input type="checkbox" name="d3" checked> س</label><label><input type="checkbox" name="d4" checked> چ</label><label><input type="checkbox" name="d5"> پ</label><label><input type="checkbox" name="d6"> ج</label></div></div><button class="uploadbtn" type="submit">ذخیره زنگ</button></form></article>
    <article class="card"><h2>زنگ‌های ذخیره‌شده</h2><div id="allist" class="list"><div class="empty">در حال بارگذاری…</div></div></article>
  </section>
  <section id="files" class="pg">
    <article class="card"><div class="sectionhead"><h2>مدیریت کارت حافظه</h2><div><button id="new-folder">＋ پوشه جدید</button> <button id="refresh-files">↻ تازه‌سازی</button></div></div><div class="muted small">پوشه فعلی</div><div id="folder" dir="auto">/</div><div id="crumbs" class="crumbs"></div><div id="flist" class="list"><div class="empty">در حال خواندن کارت…</div></div></article>
    <article class="card"><h2>بارگذاری فایل صوتی</h2><p class="note">فقط فایل MP3 پشتیبانی می‌شود. هنگام بارگذاری، پخش صدا موقتاً متوقف می‌شود. فایل ابتدا به‌صورت موقت نوشته می‌شود تا در صورت خطا، نسخه قبلی تا حد امکان حفظ شود.</p><form id="up"><div class="field"><label for="upf">انتخاب فایل MP3</label><input id="upf" type="file" accept=".mp3,audio/mpeg" required></div><button class="uploadbtn" type="submit">بارگذاری در پوشه فعلی</button><progress id="prog" class="progress" max="100" value="0" hidden></progress></form></article>
  </section>
  <section id="today" class="pg"><article class="card"><h2>برنامه امروز</h2><p id="tdate" class="muted"></p><div id="tlist"><div class="banner">برنامه امروز تا زمان اضافه شدن زمان‌بند واقعی و API ساعت در فریمور قابل محاسبه نیست.</div></div></article></section>
  <section id="settings" class="pg">
    <article class="card"><h2>اطلاعات دستگاه</h2><dl id="sinfo" class="sys"></dl></article>
    <article class="card"><h2>کنترل جوی‌استیک</h2><p class="note">ورودی آنالوگ: X=GPIO34، Y=GPIO35، کلید=GPIO33. بالا/پایین: آهنگ قبلی/بعدی؛ چپ/راست: کاهش/افزایش نرم صدا؛ کلیک کوتاه: پخش/مکث؛ نگه‌داشتن کلید: باز/بستن منوی موسیقی روی TFT. در منوی TFT بالا/پایین آهنگ را انتخاب می‌کند و کلیک آن را پخش می‌کند.</p><div class="settingrow"><span>جوی‌استیک</span><strong>فعال در فریمور (پایه‌های قابل تنظیم)</strong></div><div class="settingrow"><span>حرکت چپ/راست</span><strong>بالا/پایین: قبلی/بعدی · چپ/راست: ولوم</strong></div><div class="settingrow"><span>کلید</span><strong>کلیک: پخش/مکث · نگه‌داشتن: منوی TFT</strong></div></article>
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
const TODO=[];
let S=null,CUR=[],TM=null,AL=[],alOK=null,tmOK=null,q=Promise.resolve(),fails=0,busy=false,F='/',page='home';
function req(path,o={},ms=7000){const run=()=>{const c=new AbortController(),t=setTimeout(()=>c.abort(),ms);return fetch(path,Object.assign({signal:c.signal,cache:'no-store'},o)).finally(()=>clearTimeout(t))};const p=q.then(run,run);q=p.catch(()=>{});return p}
function toast(m,bad=false){const t=h('div',{class:'toast'+(bad?' bad':'')},m);$('#toasts').append(t);setTimeout(()=>t.remove(),4200)}
function setConn(ok,msg){for(const s of ['#conn','#conn2']){const c=$(s);if(c){c.textContent=msg;c.className='pill '+(ok?'ok':'bad')}}}
function tmText(){return TM?new Intl.DateTimeFormat('fa-IR-u-ca-persian',{dateStyle:'full',timeStyle:'short'}).format(new Date(TM.y,TM.m-1,TM.d,TM.h,TM.i,TM.s||0)):(tmOK===false?'نیازمند پشتیبانی ساعت RTC در فریمور':'نامشخص')}
async function status(){try{const r=await req('/api/status');if(!r.ok)throw Error('status');S=await r.json();fails=0;setConn(true,'متصل');renderHome();if(page==='settings')renderSettings()}catch(e){fails++;if(fails>1)S=null;setConn(false,fails>1?'ارتباط با ESP32 قطع است':'در انتظار ESP32…');renderHome()}}
async function loadTime(){try{const r=await req('/api/time');tmOK=r.ok;TM=r.ok?await r.json():null}catch(e){tmOK=false;TM=null}if(page==='home')renderHome()}
function mmss(ms){ms=Math.max(0,Math.floor((Number(ms)||0)/1000));return String(Math.floor(ms/60)).padStart(2,'0')+':'+String(ms%60).padStart(2,'0')}
function renderHome(){const ok=!!S;if($('#seekbar')&&ok){const dur=Number(S.durationMs)||0,pos=Number(S.positionMs)||0;if(document.activeElement!==$('#seekbar'))$('#seekbar').value=dur?Math.min(100,Math.round(pos*100/dur)):0;$('#ptime').textContent=mmss(pos)+' / '+mmss(dur)}if($('#eqbass')&&ok){if(document.activeElement!==$('#eqbass'))$('#eqbass').value=S.bass||0;if(document.activeElement!==$('#eqmid'))$('#eqmid').value=S.mid||0;if(document.activeElement!==$('#eqtreble'))$('#eqtreble').value=S.treble||0;$('#eqbv').textContent=($('#eqbass').value>0?'+':'')+$('#eqbass').value+' dB';$('#eqmv').textContent=($('#eqmid').value>0?'+':'')+$('#eqmid').value+' dB';$('#eqtv').textContent=($('#eqtreble').value>0?'+':'')+$('#eqtreble').value+' dB'}$('#trk').textContent=ok?(S.track||'هیچ ترکی پخش نمی‌شود'):'—';$('#st').textContent=ok?(S.playing?'در حال پخش':S.paused?'در مکث':'متوقف'):'وضعیت نامشخص';if($('#ptrk'))$('#ptrk').textContent=ok?(S.track||'موسیقی انتخاب نشده'):'—';if($('#pst'))$('#pst').textContent=ok?(S.playing?'در حال پخش':S.paused?'در مکث':'متوقف'):'وضعیت نامشخص';if($('#pvol')&&ok&&document.activeElement!==$('#pvol'))$('#pvol').value=S.volume;if($('#pvv'))$('#pvv').textContent=ok?fa(S.volume)+'٪':'—';$$('#modes button').forEach((b,i)=>b.classList.toggle('on',ok&&S.mode===i));if(ok&&document.activeElement!==$('#vol'))$('#vol').value=S.volume;$('#vv').textContent=ok?fa(S.volume)+'٪':'—';$$('.ctl button,#modes button,#vol').forEach(b=>b.disabled=!ok);const dl=$('#sys');dl.replaceChildren();const row=(k,v)=>dl.append(h('dt',{},k),h('dd',{},v));row('اتصال',$('#conn').textContent);if(ok){row('پوشه فعال',S.folder||'/');row('تعداد فایل‌های صوتی',fa(S.count||0));row('کارت حافظه',S.sdTotal!=null?`${fa(S.sdUsed)} از ${fa(S.sdTotal)} مگابایت`:'اطلاعات ظرفیت موجود نیست');if(S.upload)row('بارگذاری','در حال انجام')}row('ساعت و تاریخ',tmText())}
async function act(path){try{const r=await req(path);if(!r.ok)throw Error('request');await status();if(/^\/(play|next|prev|playfile)/.test(path)&&S&&!S.playing&&!S.paused)toast('پخش آغاز نشد؛ فایل یا فهرست پخش را بررسی کنید',true)}catch(e){toast('درخواست ناموفق بود؛ ارتباط ESP32 را بررسی کنید',true)}}
$$('.ctl button').forEach(b=>b.addEventListener('click',()=>act(b.dataset.a)));
if($('#pvol')){$('#pvol').addEventListener('change',async e=>{const v=+e.target.value;let u='/volume?v='+v;if(v>100){if(!confirm('صدای بالاتر از ۱۰۰٪ ممکن است اعوجاج ایجاد کند. ادامه؟')){await status();return}u+='&confirm=1'}await act(u)})}
$$('#modes button').forEach(b=>b.addEventListener('click',()=>act('/mode?m='+b.dataset.m)));
$('#vol').addEventListener('input',e=>$('#vv').textContent=fa(e.target.value)+'٪');
$('#vol').addEventListener('change',async e=>{const v=+e.target.value;let u='/volume?v='+v;if(v>100){if(!confirm('بلندی بالاتر از ۱۰۰٪ ممکن است باعث اعوجاج یا آسیب به بلندگو شود. ادامه می‌دهید؟')){await status();return}u+='&confirm=1'}await act(u);if(S&&S.volume!==v)toast('مقدار اعمال‌شده: '+fa(S.volume)+'٪',true)});
function fmt(b){return b==null?'':b<1024?fa(b)+' B':b<1048576?fa(Math.round(b/1024))+' KB':fa((b/1048576).toFixed(1))+' MB'}
function full(n){return (F==='/'?'':F)+'/'+n}
async function fileOp(url){try{const r=await req(url);if(!r.ok)throw Error(await r.text());await loadFiles(F);toast('عملیات فایل انجام شد')}catch(e){toast('عملیات انجام نشد: '+(e.message||'خطا'),true)}}function GenDownload(path){location.href='/download?path='+encodeURIComponent(path)}
async function loadFiles(go){const box=$('#flist');box.replaceChildren(h('div',{class:'empty'},'در حال بارگذاری…'));try{if(go!==undefined&&go!==F){const r=await req('/folder?path='+encodeURIComponent(go));if(!r.ok)throw Error('folder')}await status();if(!S)throw Error('status');F=S.folder||'/';$('#folder').textContent=F;const r=await req('/api/list');if(!r.ok)throw Error('list');CUR=await r.json();CUR.sort((a,b)=>(Number(b.d)-Number(a.d))||a.n.localeCompare(b.n));box.replaceChildren();if($('#playerlist')){const pb=$('#playerlist');pb.replaceChildren();for(const it of CUR){if(it.d)continue;const p=it.p||full(it.n);pb.append(h('div',{class:'item'},h('span',{class:'nm',dir:'auto'},'🎵 '+it.n),h('button',{class:'primary',onclick:()=>{location.hash='#player';act('/playfile?i='+it.i)}},'انتخاب و پخش')))}}if(F!=='/')box.append(h('div',{class:'item'},h('span',{class:'nm'},'📁 ..'),h('button',{onclick:()=>loadFiles(F.substring(0,F.lastIndexOf('/'))||'/')},'بالا')));if(!CUR.length)box.append(h('div',{class:'empty'},'این پوشه فایل MP3 یا زیرپوشه‌ای ندارد.'));for(const it of CUR){const path=it.p||full(it.n);const row=h('div',{class:'item'},h('span',{class:'nm',dir:'auto'},(it.d?'📁 ':'🎵 ')+it.n,h('small',{},it.d?'پوشه':fmt(it.s))));if(it.d){row.append(h('button',{onclick:()=>loadFiles(path)},'باز'),h('button',{class:'danger',onclick:async()=>{if(confirm('پوشه خالی حذف شود؟')){try{const r=await req('/rmdir?path='+encodeURIComponent(path));if(!r.ok)throw Error();await loadFiles(F);toast('پوشه حذف شد')}catch(_){toast('پوشه حذف نشد؛ احتمالاً خالی نیست',true)}}}},'حذف'))}else{const pl=h('button',{'aria-label':'پخش فایل',onclick:()=>act('/playfile?i='+it.i)},'▶');if(!(it.i>=0))pl.disabled=true;row.append(pl,h('button',{onclick:()=>{const n=prompt('نام جدید (بدون پسوند):',it.n.replace(/\.mp3$/i,''));if(n)fileOp('/rename?path='+encodeURIComponent(path)+'&name='+encodeURIComponent(n))}},'نام'),h('button',{onclick:()=>{const dst=prompt('مسیر مقصد کامل روی کارت SD:',(F==='/'?'':F+'/')+it.n.replace(/\.mp3$/i,'_copy.mp3'));if(dst)fileOp('/copy?path='+encodeURIComponent(path)+'&dest='+encodeURIComponent(dst))}},'کپی'),h('button',{onclick:()=>{const dst=prompt('مسیر مقصد کامل روی کارت SD:',(F==='/'?'':F+'/')+it.n);if(dst)fileOp('/move?path='+encodeURIComponent(path)+'&dest='+encodeURIComponent(dst))}},'انتقال'),h('button',{onclick:()=>GenDownload(path)},'دریافت'),h('button',{class:'danger','aria-label':'حذف فایل',onclick:()=>del(it.n,path)},'×'))}box.append(row)}const c=$('#crumbs');c.replaceChildren(h('button',{onclick:()=>loadFiles('/')},'ریشه'));let acc='';F.split('/').filter(Boolean).forEach(s=>{acc+='/'+s;const p=acc;c.append(h('span',{},'›'),h('button',{onclick:()=>loadFiles(p)},s))})}catch(e){box.replaceChildren(h('div',{class:'empty'},'خواندن کارت حافظه ناموفق بود. اتصال یا کارت SD را بررسی کنید.'));toast('بارگذاری فهرست فایل ناموفق بود',true)}}
async function del(n,p){if(!confirm(`فایل «${n}» برای همیشه حذف شود؟`))return;try{const r=await req('/delete?path='+encodeURIComponent(p));if(!r.ok)throw Error('delete');await loadFiles(F);toast('درخواست حذف ارسال شد')}catch(e){toast('حذف ناموفق بود',true)}}
$('#refresh-files').addEventListener('click',()=>loadFiles());
$('#new-folder').addEventListener('click',async()=>{const name=prompt('نام پوشه جدید (فقط حروف، عدد، خط تیره یا زیرخط):');if(!name)return;try{const r=await req('/mkdir?name='+encodeURIComponent(name));if(!r.ok)throw Error();await loadFiles(F);toast('درخواست ساخت پوشه انجام شد')}catch(_){toast('ساخت پوشه ناموفق بود؛ نام یا کارت حافظه را بررسی کنید',true)}});
$('#up').addEventListener('submit',e=>{e.preventDefault();const f=$('#upf').files[0];if(!f||busy)return;if(!/\.mp3$/i.test(f.name)){toast('فقط فایل MP3 پشتیبانی می‌شود',true);return}if(S&&(S.playing||S.paused)&&!confirm('پخش هنگام بارگذاری متوقف می‌شود. ادامه می‌دهید؟'))return;const fd=new FormData();fd.append('file',f);const x=new XMLHttpRequest(),pr=$('#prog');busy=true;pr.hidden=false;pr.value=0;x.open('POST','/upload');x.timeout=900000;x.upload.onprogress=ev=>{if(ev.lengthComputable)pr.value=ev.loaded/ev.total*100};const end=()=>{busy=false;pr.hidden=true};x.onload=async()=>{end();await loadFiles(F);const ok=CUR.some(i=>i.n===f.name);toast(ok?'بارگذاری انجام شد':'فایل روی کارت تأیید نشد؛ نام یا فضای کارت را بررسی کنید',!ok);$('#up').reset()};x.onerror=x.ontimeout=()=>{end();toast('بارگذاری ناموفق بود؛ ارتباط را بررسی کنید',true)};x.send(fd)});
async function loadAlarms(){try{const r=await req('/api/alarms');alOK=r.ok;AL=r.ok?await r.json():[]}catch(e){alOK=false;AL=[]}const b=$('#alban');b.textContent=alOK?'زمان‌بند فعال است.':'خطا در دریافت زمان‌بند';const box=$('#allist');box.replaceChildren();if(!AL.length){box.append(h('div',{class:'empty'},'هنوز زنگی ثبت نشده است.'));return}for(const a of AL){const row=h('div',{class:'item'},h('span',{class:'nm'},`${a.time} — ${a.name}`,h('small',{},`${a.file||''} · ${a.schedule||''} · تکرار ${a.repeat||1}`)),h('button',{onclick:async()=>{await req('/alarm/toggle',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body:'id='+encodeURIComponent(a.id)});await loadAlarms()}},a.enabled?'خاموش':'روشن'),h('button',{class:'danger',onclick:async()=>{if(confirm('این زنگ حذف شود؟')){await req('/alarm/delete',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body:'id='+encodeURIComponent(a.id)});await loadAlarms()}}},'حذف'));box.append(row)}}
$('#schedule').addEventListener('change',()=>{$('#datefield').hidden=$('#schedule').value!=='once';$('#customdays').hidden=$('#schedule').value!=='custom'});
if($('#clockdt')&&!$('#clockdt').value){const d=new Date();const z=n=>String(n).padStart(2,'0');$('#clockdt').value=d.getFullYear()+'-'+z(d.getMonth()+1)+'-'+z(d.getDate())+'T'+z(d.getHours())+':'+z(d.getMinutes())}
$('#clockform').addEventListener('submit',async e=>{e.preventDefault();const body=new URLSearchParams(new FormData(e.target));try{const r=await req('/clock',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body});if(!r.ok)throw Error();toast('ساعت دستگاه تنظیم شد');await loadTime();await loadAlarms()}catch(_){toast('تنظیم ساعت ناموفق بود',true)}});
$('#alarmform').addEventListener('submit',async e=>{e.preventDefault();const body=new URLSearchParams(new FormData(e.target));try{const r=await req('/alarm/add',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body});if(!r.ok)throw Error();toast('درخواست ذخیره زنگ ارسال شد');await loadAlarms();}catch(_){toast('ذخیره زنگ ناموفق بود',true)}});
async function loadAlarmFiles(){try{const r=await req('/api/mp3');if(!r.ok)throw Error();const files=await r.json(),s=$('#alarmFile');s.replaceChildren();for(const f of files)s.append(h('option',{value:f},f));if(!files.length)s.append(h('option',{value:''},'فایل MP3 پیدا نشد'))}catch(_){$('#alarmFile').replaceChildren(h('option',{value:''},'فهرست فایل ناموفق'))}}
async function renderToday(){await Promise.all([loadTime(),loadAlarms()]);$('#tdate').textContent=tmText();const b=$('#tlist');b.replaceChildren();if(!TM||!alOK){b.append(h('div',{class:'banner'},'برای نمایش برنامه امروز، فریمور باید ساعت واقعی و APIهای /api/time و /api/alarms را ارائه کند. در نسخه فعلی برنامه نمونه ساخته نمی‌شود.'));return}const hm=('0'+TM.h).slice(-2)+':'+('0'+TM.i).slice(-2),ds=`${TM.y}-${('0'+TM.m).slice(-2)}-${('0'+TM.d).slice(-2)}`;const t=AL.filter(a=>a.date?a.date===ds:(Number(a.days||0)&(1<<TM.dow))!==0).sort((a,b)=>a.time.localeCompare(b.time));if(!t.length)b.append(h('div',{class:'empty'},'امروز برنامه‌ای ثبت نشده است.'));t.forEach(a=>b.append(h('div',{class:'item'},h('span',{class:'nm'},`${a.time} — ${a.name}`,h('small',{},a.file||'')),h('span',{class:'pill '+(a.enabled?'ok':'')},a.enabled?(a.time>hm?'فعال':'گذشته'):'غیرفعال'))))}
function renderSettings(){const dl=$('#sinfo');dl.replaceChildren();const row=(k,v)=>dl.append(h('dt',{},k),h('dd',{},v));row('آدرس محلی',location.host||'مستقیم');row('وضعیت اتصال',$('#conn').textContent);row('API وضعیت','/api/status');row('API فهرست فایل','/api/list');row('فهرست فعال',S?S.folder:'—');row('بلندی صدا',S?fa(S.volume)+'٪':'—');row('ساعت',tmText());row('کارت حافظه',S&&S.sdTotal!=null?`${fa(S.sdUsed)} / ${fa(S.sdTotal)} MB`:'نامشخص')}

let seekTimer=null;$('#seekbar').addEventListener('change',async e=>{const p=+e.target.value;try{const r=await req('/seek?p='+p);if(!r.ok)throw Error();toast('درخواست جابه‌جایی ارسال شد')}catch(_){toast('جابه‌جایی ناموفق بود؛ فایل ممکن است VBR باشد',true)}});['eqbass','eqmid','eqtreble'].forEach(id=>$('#'+id).addEventListener('input',()=>{$('#eqbv').textContent=(+$('#eqbass').value>0?'+':'')+$('#eqbass').value+' dB';$('#eqmv').textContent=(+$('#eqmid').value>0?'+':'')+$('#eqmid').value+' dB';$('#eqtv').textContent=(+$('#eqtreble').value>0?'+':'')+$('#eqtreble').value+' dB'}));$('#eqapply').addEventListener('click',async()=>{try{const r=await req('/eq?bass='+$('#eqbass').value+'&mid='+$('#eqmid').value+'&treble='+$('#eqtreble').value);if(!r.ok)throw Error();toast('تنظیم اکولایزر در صف اعمال قرار گرفت')}catch(_){toast('اعمال اکولایزر ناموفق بود',true)}});
$('#reset').addEventListener('click',async()=>{if(!confirm('بلندی صدا روی ۲۵٪ و حالت پخش روی «یک‌بار» تنظیم شود؟'))return;await act('/volume?v=25');await act('/mode?m=once')});
function route(){page=(location.hash||'#home').slice(1);if(!$('#'+page))page='home';$$('.pg').forEach(s=>s.classList.toggle('on',s.id===page));$$('#tabs a').forEach(a=>{const on=a.getAttribute('href')==='#'+page;a.classList.toggle('on',on);if(on)a.setAttribute('aria-current','page');else a.removeAttribute('aria-current')});const names={home:'داشبورد',player:'پخش موسیقی',alarms:'زنگ‌ها و برنامه‌ها',files:'مدیریت کارت حافظه',today:'برنامه امروز',settings:'تنظیمات'};$('#pagetitle').textContent=names[page]||names.home;if(page==='alarms'){loadAlarms();loadAlarmFiles();loadTime()}else if(page==='player'){loadFiles()}else if(page==='files')loadFiles();else if(page==='today')renderToday();else if(page==='settings')renderSettings()}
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
  Serial.println("[WEB] PLAY");

  if (uploadActive)
  {
    Serial.println("[WEB] PLAY BLOCKED - UPLOAD");

    redirectHome();

    return;
  }

  if (paused)
  {
    // Re-enable I2S before allowing the MP3 decoder to continue.
    // I2S is stopped while paused to prevent the driver repeating
    // the last DMA buffer as a sustained tone.
    if (audioOutput == nullptr || !audioOutput->begin())
    {
      Serial.println("[PLAYER] RESUME FAILED - I2S OUTPUT");
      webNotice = "Resume failed. Press Stop, then Play to restart the track.";
      redirectHome();
      return;
    }

    paused = false;
    playing = true;

    Serial.println("[PLAYER] RESUME");

    redirectHome();

    return;
  }

  if (!playing)
  {
    playCurrent();
  }
  else
  {
    Serial.println("[PLAYER] ALREADY PLAYING");
  }

  redirectHome();
}

// ============================================================
// PAUSE
// ============================================================

void handlePause()
{
  Serial.println("[WEB] PAUSE");

  if (playing && mp3 != nullptr)
  {
    // Stop I2S DMA while retaining the MP3 decoder and file position.
    // Otherwise some I2S drivers repeat the last DMA buffer and create
    // a continuous tone instead of silence.
    if (audioOutput != nullptr)
    {
      audioOutput->stop();
    }

    paused = true;
    playing = false;

    Serial.println("[PLAYER] PAUSED - I2S STOPPED");
  }

  redirectHome();
}

// ============================================================
// STOP
// ============================================================

void handleStop()
{
  Serial.println("[WEB] STOP");

  stopAudio();

  Serial.println("[PLAYER] STOPPED");

  redirectHome();
}

// ============================================================
// NEXT
// ============================================================

void handleNext()
{
  nextTrack();

  redirectHome();
}

// ============================================================
// PREVIOUS
// ============================================================

void handlePrevious()
{
  previousTrack();

  redirectHome();
}

// ============================================================
// PLAY FILE
// ============================================================

void handlePlayFile()
{
  Serial.println("[WEB] PLAY FILE");

  if (!webServer.hasArg("i"))
  {
    redirectHome();
    return;
  }

  int index = webServer.arg("i").toInt();

  Serial.print("[WEB] INDEX = ");
  Serial.println(index);

  if (index < 0 || index >= playlistCount)
  {
    Serial.println("[WEB] INVALID INDEX");

    redirectHome();
    return;
  }

  if (alarmPlaybackActive) stopAudio();
  currentIndex = index;

  playCurrent();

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

  stopAudio();

  currentFolder = path;

  buildPlaylist();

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

  if (value < 0)
    value = 0;

  if (value > 300)
    value = 300;

  // ----------------------------------------------------------
  // Above 100% requires a second explicit confirmation.
  // ----------------------------------------------------------

  if (value > 100)
  {
    bool confirmed =
      webServer.hasArg("confirm") &&
      webServer.arg("confirm") == "1";

    if (!confirmed)
    {
      String page;

      page += F(
        "<!DOCTYPE html>"
        "<html>"
        "<head>"
        "<meta charset='UTF-8'>"
        "<meta name='viewport' content='width=device-width,initial-scale=1'>"
        "<title>Volume Boost</title>"
        "<style>"
        "body{background:#101016;color:#eee;font-family:Arial;text-align:center;padding:30px}"
        ".box{max-width:430px;margin:auto;background:#19191f;padding:25px;border-radius:24px}"
        "a{display:block;padding:14px;margin-top:12px;border-radius:14px;text-decoration:none}"
        ".yes{background:#a98cf5;color:white}"
        ".no{background:#292932;color:white}"
        "</style>"
        "</head>"
        "<body>"
        "<div class='box'>"
        "<h2>Volume Boost</h2>"
        "<p>"
        "You selected "
      );

      page += String(value);

      page += F(
        "% volume."
        "</p>"
        "<p>"
        "Digital gain above 100% may cause clipping or distortion."
        "</p>"
        "<a class='yes' href='/volume?v="
      );

      page += String(value);

      page += F(
        "&confirm=1'>Continue</a>"
        "<a class='no' href='/'>Cancel</a>"
        "</div>"
        "</body>"
        "</html>"
      );

      webServer.send(
        200,
        "text/html; charset=utf-8",
        page
      );

      return;
    }
  }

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

void handleDelete()
{
  Serial.println("[WEB] DELETE");

  if (!webServer.hasArg("path"))
  {
    redirectHome();
    return;
  }

  String path =
    normalizePath(
      webServer.arg("path")
    );

  if (path == "/" || !safePath(path) || !SD.exists(path))
  {
    webServer.send(400, "text/plain; charset=utf-8", "Invalid or missing path");
    return;
  }

  File deleteTarget = SD.open(path, FILE_READ);
  if (!deleteTarget || deleteTarget.isDirectory())
  {
    if (deleteTarget) deleteTarget.close();
    webServer.send(400, "text/plain; charset=utf-8", "File required");
    return;
  }
  deleteTarget.close();

  if (path == currentTrack)
  {
    stopAudio();
  }

  bool ok = SD.remove(path);

  if (!ok)
  {
    Serial.print("[WEB] DELETE FAILED: ");
    Serial.println(path);
  }
  else
  {
    Serial.print("[WEB] DELETED: ");
    Serial.println(path);
  }

  buildPlaylist();

  redirectHome();
}

// ============================================================
// UPLOAD
// ============================================================

// uploadFile is declared once in the SD globals section above.
String uploadFinalPath;
String uploadTempPath;
String uploadBackupPath;
bool uploadWriteFailed = false;
uint64_t uploadBytesWritten = 0;

// Uploads are written to a temporary file first. The old file is retained
// until the new upload has been fully written and the rename succeeds.

// ------------------------------------------------------------

void handleUpload()
{
  HTTPUpload& upload = webServer.upload();

  if (upload.status == UPLOAD_FILE_START)
  {
    Serial.println("\n[UPLOAD] START");
    uploadActive = true;
    uploadWriteFailed = false;
    uploadBytesWritten = 0;

    // SD writes and audio reads share the SPI bus; suspend playback during upload.
    stopAudio();

    String filename = getFileName(upload.filename);
    filename.trim();
    if (!isMP3(filename) || filename.length() < 5 || filename.indexOf("..") >= 0 ||
        filename.indexOf('/') >= 0 || filename.indexOf('\\') >= 0)
    {
      Serial.println("[UPLOAD] REJECTED: invalid MP3 filename");
      uploadWriteFailed = true;
      uploadActive = false;
      webNotice = "بارگذاری رد شد؛ نام فایل یا پسوند MP3 معتبر نیست.";
      return;
    }

    uploadFinalPath = currentFolder == "/" ? "/" + filename : currentFolder + "/" + filename;
    uploadTempPath = uploadFinalPath + ".uploading";
    uploadBackupPath = uploadFinalPath + ".previous";

    if (!safePath(uploadFinalPath) || !safePath(uploadTempPath) || !safePath(uploadBackupPath))
    {
      uploadWriteFailed = true;
      uploadActive = false;
      webNotice = "مسیر فایل معتبر نیست.";
      return;
    }

    if (SD.exists(uploadTempPath)) SD.remove(uploadTempPath);
    uploadFile = SD.open(uploadTempPath, FILE_WRITE);
    if (!uploadFile)
    {
      Serial.println("[UPLOAD] OPEN FAILED");
      uploadWriteFailed = true;
      uploadActive = false;
      webNotice = "ایجاد فایل موقت روی کارت حافظه ناموفق بود.";
      return;
    }
    Serial.printf("[UPLOAD] TEMP: %s\n", uploadTempPath.c_str());
  }
  else if (upload.status == UPLOAD_FILE_WRITE)
  {
    if (!uploadWriteFailed && uploadFile)
    {
      size_t written = uploadFile.write(upload.buf, upload.currentSize);
      uploadBytesWritten += written;
      if (written != upload.currentSize)
      {
        uploadWriteFailed = true;
        Serial.printf("[UPLOAD] WRITE ERROR: expected=%u actual=%u\n",
                      (unsigned)upload.currentSize, (unsigned)written);
      }
    }
    else uploadWriteFailed = true;
  }
  else if (upload.status == UPLOAD_FILE_END)
  {
    if (uploadFile)
    {
      uploadFile.flush();
      uploadFile.close();
    }

    bool ok = !uploadWriteFailed && uploadBytesWritten > 0 && SD.exists(uploadTempPath);
    File verify = ok ? SD.open(uploadTempPath, FILE_READ) : File();
    if (ok)
    {
      if (!verify || verify.isDirectory() || verify.size() != uploadBytesWritten) ok = false;
      if (verify) verify.close();
    }

    // Preserve the previous destination until the temporary file is ready.
    bool hadOriginal = SD.exists(uploadFinalPath);
    if (ok && SD.exists(uploadBackupPath)) SD.remove(uploadBackupPath);
    if (ok && hadOriginal && !SD.rename(uploadFinalPath, uploadBackupPath)) ok = false;
    if (ok && !SD.rename(uploadTempPath, uploadFinalPath))
    {
      ok = false;
      if (hadOriginal && SD.exists(uploadBackupPath)) SD.rename(uploadBackupPath, uploadFinalPath);
    }

    if (ok)
    {
      if (SD.exists(uploadBackupPath)) SD.remove(uploadBackupPath);
      Serial.printf("[UPLOAD] READY: %s (%llu bytes)\n", uploadFinalPath.c_str(), (unsigned long long)uploadBytesWritten);
      webNotice = "بارگذاری فایل با موفقیت انجام شد.";
    }
    else
    {
      Serial.println("[UPLOAD] FAILED: incomplete write or rename failure");
      if (SD.exists(uploadTempPath)) SD.remove(uploadTempPath);
      if (hadOriginal && !SD.exists(uploadFinalPath) && SD.exists(uploadBackupPath)) SD.rename(uploadBackupPath, uploadFinalPath);
      webNotice = "بارگذاری کامل نشد؛ فایل قبلی در صورت وجود حفظ شد.";
    }

    uploadActive = false;
    buildPlaylist();
  }
  else if (upload.status == UPLOAD_FILE_ABORTED)
  {
    Serial.println("[UPLOAD] ABORTED");
    if (uploadFile) uploadFile.close();
    if (SD.exists(uploadTempPath)) SD.remove(uploadTempPath);
    // Roll back a backup if a previous commit was interrupted.
    if (SD.exists(uploadBackupPath) && !SD.exists(uploadFinalPath)) SD.rename(uploadBackupPath, uploadFinalPath);
    uploadActive = false;
    uploadWriteFailed = true;
    webNotice = "بارگذاری لغو شد؛ فایل موقت پاک‌سازی شد.";
  }
}

// ============================================================
// UPLOAD RESPONSE
// ============================================================

void handleUploadDone()
{
  redirectHome();
}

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
  a.file=normalizePath(webServer.arg("alarmFile"));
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

  if(!validAlarmRecord(a)||!SD.exists(a.file)) { Serial.println("[ALARM] Invalid fields or MP3 path");webNotice="Alarm was not saved. Check the name, time, selected MP3, day/date, repeats and gain.";redirectHome();return; }
  File f=SD.open(a.file,FILE_READ); bool isFile=f&&!f.isDirectory();if(f)f.close();if(!isFile){Serial.println("[ALARM] Selected path is not a file");webNotice="The selected path is not an MP3 file.";redirectHome();return;}
  for(int i=0;i<alarmCount;++i)if(alarms[i].enabled&&a.enabled&&schedulesOverlap(a,alarms[i])){Serial.println("[ALARM] Conflict: another enabled alarm has the same time");webNotice="An enabled alarm already uses this time on an overlapping day/date. Change its time or days.";redirectHome();return;}
  alarms[alarmCount++]=a;
  if(!saveAlarmsToSD()){--alarmCount;Serial.println("[ALARM] Could not save to SD card");webNotice="Could not save the alarm to the SD card. Check the card.";redirectHome();return;}
  ++nextAlarmId;if(!nextAlarmId)nextAlarmId=1;
  Serial.printf("[ALARM] Added id=%lu at %s\n",(unsigned long)a.id,a.time.c_str());
  webNotice="Alarm saved successfully.";
  redirectHome();
}

void handleAlarmDelete()
{
  uint32_t id=(uint32_t)webServer.arg("id").toInt();int ix=findAlarmIndex(id);
  if(ix<0){redirectHome();return;}
  if(alarmPlaybackActive&&activeAlarmId==id)stopAudio();
  AlarmItem removed=alarms[ix];
  for(int i=ix;i<alarmCount-1;++i)alarms[i]=alarms[i+1];--alarmCount;
  if(!saveAlarmsToSD()){for(int i=alarmCount;i>ix;--i)alarms[i]=alarms[i-1];alarms[ix]=removed;++alarmCount;Serial.println("[ALARM] Delete save failed");webNotice="Could not save the deletion to SD card.";}else webNotice="Alarm deleted.";
  redirectHome();
}

void handleAlarmToggle()
{
  uint32_t id=(uint32_t)webServer.arg("id").toInt();int ix=findAlarmIndex(id);
  if(ix<0){redirectHome();return;}
  bool old=alarms[ix].enabled;alarms[ix].enabled=!old;
  if(alarms[ix].enabled){for(int i=0;i<alarmCount;++i){if(i!=ix&&alarms[i].enabled&&schedulesOverlap(alarms[ix],alarms[i])){alarms[ix].enabled=old;Serial.println("[ALARM] Cannot enable: schedule conflict");webNotice="Cannot enable: another enabled alarm has the same time on an overlapping day/date.";redirectHome();return;}}}
  if(!saveAlarmsToSD()){alarms[ix].enabled=old;Serial.println("[ALARM] Toggle save failed");webNotice="Could not save this alarm change to SD card.";}else webNotice=alarms[ix].enabled?"Alarm enabled.":"Alarm disabled.";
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
  // Reset decoder at the approximate MP3 byte position. Exact duration depends on VBR metadata.
  bool ok=startTrack(path,bytePos);
  if(!ok) webServer.send(500,"text/plain","Seek/restart failed"); else webServer.send(202,"text/plain","Seek queued");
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
    ",\"positionMs\":" + String((uint32_t)(seekBaseMs + ((playing && !paused) ? millis()-trackStartedMs : 0))) +
    ",\"durationMs\":" + String(trackDurationMs) +
    ",\"bass\":" + String(eqBass,1) + ",\"mid\":" + String(eqMid,1) + ",\"treble\":" + String(eqTreble,1) +
    ",\"upload\":" + String(uploadActive ? "true" : "false") +
    ",\"sdTotal\":" + String((uint32_t)(SD.totalBytes() / 1048576ULL)) +
    ",\"sdUsed\":" + String((uint32_t)(SD.usedBytes() / 1048576ULL)) + "}";
  webServer.sendHeader("Cache-Control", "no-store");
  webServer.send(200, "application/json; charset=utf-8", j);
}

void handleApiList()
{
  String j = "[";
  File dir = SD.open(currentFolder);
  bool first = true;
  if (dir && dir.isDirectory())
  {
    File e;
    while ((e = dir.openNextFile()))
    {
      String n = getFileName(e.name()); bool isDir = e.isDirectory();
      if (!isDir && !isMP3(n)) { e.close(); continue; }
      if (n.endsWith(".tmp") || n.indexOf("..") >= 0) { e.close(); continue; }
      String path = (currentFolder == "/") ? "/" + n : currentFolder + "/" + n;
      int idx = -1;
      if (!isDir) for (int i=0;i<playlistCount;i++) if (playlist[i] == path) { idx=i; break; }
      if (!first) j += ","; first=false;
      j += "{\"n\":\"" + jsonEscape(n) + "\",\"d\":" + String(isDir ? "true" : "false") +
           ",\"s\":" + String((uint32_t)e.size()) + ",\"i\":" + String(idx) +
           ",\"p\":\"" + jsonEscape(path) + "\"}";
      e.close();
    }
    dir.close();
  }
  j += "]"; webServer.sendHeader("Cache-Control", "no-store"); webServer.send(200, "application/json; charset=utf-8", j);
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
    j+="{\"id\":"+String(a.id)+",\"name\":\""+jsonEscape(a.name)+"\",\"time\":\""+jsonEscape(a.time)+"\",\"file\":\""+jsonEscape(a.file)+"\",\"enabled\":"+String(a.enabled?"true":"false")+",\"date\":\""+jsonEscape(a.date)+"\",\"schedule\":\""+jsonEscape(alarmScheduleText(a))+"\",\"days\":"+String(a.daysMask)+",\"repeat\":"+String(a.repeatCount)+",\"gain\":"+String(a.gain,2)+"}";
  }
  j+="]"; webServer.sendHeader("Cache-Control","no-store"); webServer.send(200,"application/json; charset=utf-8",j);
}

void appendMp3PathsJson(String& out, const String& folder, int depth, bool& first)
{
  if(depth>5)return; File dir=SD.open(folder); if(!dir||!dir.isDirectory()){if(dir)dir.close();return;}
  File e; while((e=dir.openNextFile())){String n=getFileName(e.name());bool isDir=e.isDirectory();String p=(folder=="/")?"/"+n:folder+"/"+n;e.close();if(n.indexOf("..")>=0||n.endsWith(".tmp"))continue;if(isDir)appendMp3PathsJson(out,p,depth+1,first);else if(isMP3(n)&&safePath(p)){if(!first)out+=",";first=false;out+="\""+jsonEscape(p)+"\"";}}dir.close();
}
void handleApiMp3(){String j="[";bool first=true;appendMp3PathsJson(j,"/",0,first);j+="]";webServer.send(200,"application/json; charset=utf-8",j);}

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
  buildPlaylist();webServer.send(200,"text/plain","OK");
}
void handleRemoveFolder()
{
  String path=webServer.arg("path");path=normalizePath(path);
  if(path=="/"||path.indexOf("..")>=0||path.indexOf('/')<0||!SD.exists(path)){webServer.send(400,"text/plain","Invalid path");return;}
  File d=SD.open(path);if(!d||!d.isDirectory()){if(d)d.close();webServer.send(400,"text/plain","Not a directory");return;}
  File e=d.openNextFile();if(e){e.close();d.close();webServer.send(409,"text/plain","Directory not empty");return;}d.close();
  if(!SD.rmdir(path)){webServer.send(500,"text/plain","rmdir failed");return;}
  if(currentFolder==path)currentFolder="/";buildPlaylist();webServer.send(200,"text/plain","OK");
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
void handleRename(){String path=normalizePath(webServer.arg("path"));String name=webServer.arg("name");name.trim();if(!safePath(path)||path=="/"||!SD.exists(path)||!validFolderName(name)){webServer.send(400,"text/plain","Invalid path/name");return;}int slash=path.lastIndexOf('/');String parent=slash<=0?"/":path.substring(0,slash);String dst=parent=="/"?"/"+name:parent+"/"+name;if(!isDirectoryPath(path)&&isMP3(path)&&!isMP3(name))dst+=".mp3";if(SD.exists(dst)){webServer.send(409,"text/plain","Already exists");return;}if(path==currentTrack)stopAudio();if(!SD.rename(path,dst)){webServer.send(500,"text/plain","Rename failed");return;}if(currentFolder==path)currentFolder=dst;buildPlaylist();webServer.send(200,"text/plain","OK");}
void handleCopy(){String path=normalizePath(webServer.arg("path"));String dst=normalizePath(webServer.arg("dest"));if(!safePath(path)||!safePath(dst)||path=="/"||dst=="/"||path==dst||dst.startsWith(path+"/")){webServer.send(400,"text/plain","Invalid paths");return;}if(!SD.exists(path)){webServer.send(404,"text/plain","Source missing");return;}if(!copyTree(path,dst)){webServer.send(500,"text/plain","Copy failed; destination may exist or SD may be full");return;}buildPlaylist();webServer.send(200,"text/plain","OK");}
void handleMove(){String path=normalizePath(webServer.arg("path"));String dst=normalizePath(webServer.arg("dest"));if(!safePath(path)||!safePath(dst)||path=="/"||dst=="/"||path==dst||dst.startsWith(path+"/")){webServer.send(400,"text/plain","Invalid paths");return;}if(!SD.exists(path)||SD.exists(dst)){webServer.send(409,"text/plain","Missing source or destination exists");return;}if(path==currentTrack)stopAudio();if(!SD.rename(path,dst)){webServer.send(500,"text/plain","Move failed");return;}if(currentFolder==path)currentFolder="/";buildPlaylist();webServer.send(200,"text/plain","OK");}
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

  TJpgDec.setJpgScale(
    1
  );

  TJpgDec.setCallback(
    tftOutput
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
// FREE JPEG BUFFER
// ============================================================

void freeJpegBuffer()
{
  if (jpgBuffer != nullptr)
  {
    free(jpgBuffer);

    jpgBuffer = nullptr;
  }

  jpgSize = 0;
  jpgCapacity = 0;
}

// ============================================================
// RESERVE JPEG BUFFER
// ============================================================

bool reserveJpegBuffer(
  size_t required
)
{
  if (required > MAX_JPEG_SIZE)
  {
    return false;
  }

  if (required <= jpgCapacity)
  {
    return true;
  }

  size_t newCapacity;

  if (jpgCapacity == 0)
  {
    newCapacity = 16 * 1024;
  }
  else
  {
    newCapacity = jpgCapacity;
  }

  while (newCapacity < required)
  {
    newCapacity *= 2;

    if (newCapacity > MAX_JPEG_SIZE)
    {
      newCapacity = MAX_JPEG_SIZE;
      break;
    }
  }

  // Keep a safety margin for Wi-Fi, the web server, JPEG decoding and TFT work.
  // ESP32-WROOM boards commonly have no PSRAM, so the nominal file-size limit
  // must never be treated as a guaranteed allocatable RAM size.
  const size_t freeHeap = ESP.getFreeHeap();
  if (freeHeap <= JPEG_HEAP_RESERVE || newCapacity > freeHeap - JPEG_HEAP_RESERVE)
  {
    Serial.printf("[RAM] JPEG buffer denied | need=%u | free=%u | reserve=%u\n",
                  (unsigned)newCapacity, (unsigned)freeHeap, (unsigned)JPEG_HEAP_RESERVE);
    return false;
  }

  uint8_t* newBuffer =
    (uint8_t*)realloc(
      jpgBuffer,
      newCapacity
    );

  if (newBuffer == nullptr)
  {
    return false;
  }

  jpgBuffer = newBuffer;
  jpgCapacity = newCapacity;

  return true;
}

// ============================================================
// DRAW JPEG FROM RAM
// ============================================================

bool drawRamJpeg()
{
  if (
    jpgBuffer == nullptr ||
    jpgSize == 0
  )
  {
    Serial.println(
      "[IMAGE] No JPEG in RAM"
    );

    return false;
  }

  uint16_t imageWidth = 0;
  uint16_t imageHeight = 0;

  JRESULT sizeResult =
    TJpgDec.getJpgSize(
      &imageWidth,
      &imageHeight,
      jpgBuffer,
      jpgSize
    );

  if (sizeResult != JDR_OK)
  {
    Serial.print(
      "[IMAGE] JPEG size error: "
    );

    Serial.println(
      (int)sizeResult
    );

    return false;
  }

  if (imageWidth > tft.width() || imageHeight > tft.height())
  {
    Serial.printf("[IMAGE] JPEG dimensions exceed TFT: %u x %u (TFT %u x %u)\n",
                  imageWidth, imageHeight, tft.width(), tft.height());
    return false;
  }

  Serial.print(
    "[IMAGE] JPEG: "
  );

  Serial.print(
    imageWidth
  );

  Serial.print(
    " x "
  );

  Serial.print(
    imageHeight
  );

  Serial.print(
    " / "
  );

  Serial.print(
    jpgSize
  );

  Serial.println(
    " bytes"
  );

  tft.fillScreen(
    TFT_BLACK
  );

  JRESULT drawResult =
    TJpgDec.drawJpg(
      0,
      0,
      jpgBuffer,
      jpgSize
    );

  if (drawResult != JDR_OK)
  {
    Serial.print(
      "[IMAGE] JPEG draw error: "
    );

    Serial.println(
      (int)drawResult
    );

    return false;
  }

  Serial.println(
    "[IMAGE] DISPLAY OK"
  );

  return true;
}

// ============================================================
// WEB PAGE
// ============================================================

const char MAIN_PAGE[] PROGMEM = R"rawliteral(
<!DOCTYPE html>
<html lang="fa" dir="rtl">
<head>
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width, initial-scale=1.0">
<title>ESP32 Display Editor - V4 SD</title>
<style>
*{box-sizing:border-box}
:root{color-scheme:dark;--bg:#080f1c;--panel:#111d2d;--panel2:#0d1725;--line:#26384d;--text:#eaf1fa;--muted:#91a4ba;--mint:#61e2bd;--blue:#5b9cff;--shadow:0 16px 38px rgba(0,0,0,.24)}
body{margin:0;padding:24px clamp(12px,2.4vw,32px) 36px;background:radial-gradient(ellipse at 12% 0%,rgba(38,105,143,.22),transparent 34%),radial-gradient(ellipse at 92% 10%,rgba(75,63,151,.18),transparent 30%),var(--bg);color:var(--text);font-family:Tahoma,Arial,sans-serif;line-height:1.55}
.appHeader{max-width:1280px;margin:0 auto 20px;padding:22px 24px;border:1px solid #2c435a;border-radius:20px;background:linear-gradient(120deg,rgba(23,43,65,.98),rgba(17,29,47,.96));box-shadow:var(--shadow);position:relative;overflow:hidden}
.appHeader:after{content:"";position:absolute;inset:auto -60px -110px auto;width:260px;height:260px;border:1px solid rgba(97,226,189,.16);border-radius:50%;box-shadow:0 0 0 24px rgba(97,226,189,.035),0 0 0 50px rgba(97,226,189,.025);pointer-events:none}
.brandLine{display:flex;align-items:center;gap:12px;margin-bottom:12px}.brandMark{width:42px;height:42px;border-radius:13px;display:grid;place-items:center;background:linear-gradient(145deg,#2c9b9b,#2762a5);font-size:21px;box-shadow:0 8px 22px rgba(31,143,153,.22)}
.brandName{font-size:11px;letter-spacing:1.8px;font-weight:bold;color:#9eb5cb}.versionTag{margin-right:auto;border:1px solid rgba(97,226,189,.28);background:rgba(97,226,189,.08);color:#91f0d4;border-radius:30px;padding:5px 11px;font-size:11px;white-space:nowrap}
h1{text-align:right;font-size:clamp(21px,3vw,30px);line-height:1.35;margin:0 0 6px;font-weight:800}.sub{text-align:right;color:#a9bbce;margin:0;max-width:760px;font-size:13px}
.panel{max-width:1280px;margin:0 auto 16px;padding:18px;background:linear-gradient(155deg,rgba(20,34,52,.98),rgba(14,25,40,.98));border:1px solid var(--line);border-radius:16px;box-shadow:var(--shadow);min-width:0}
.panelTitle{font-weight:800;color:#9cebd5;margin-bottom:14px;padding-bottom:10px;border-bottom:1px solid rgba(119,153,181,.16);display:flex;align-items:center;gap:9px}.panelTitle:before{content:"";width:4px;height:18px;border-radius:5px;background:linear-gradient(#6ce6c4,#579bff)}
.grid{display:grid;grid-template-columns:repeat(auto-fit,minmax(145px,1fr));gap:12px;align-items:end}
.field{display:flex;flex-direction:column;gap:6px;text-align:right;min-width:0}.field label{font-size:12px;color:#c2d0df}.field input,.field select,.field textarea{width:100%;min-width:0;padding:10px 11px;border:1px solid #354b63;border-radius:9px;background:#091523;color:#f5f8fc;font-size:14px;outline:none;transition:border-color .18s,box-shadow .18s}.field input:focus,.field select:focus,.field textarea:focus{border-color:#57bfa9;box-shadow:0 0 0 3px rgba(87,191,169,.13)}
.field input[type=color]{height:42px;padding:4px}.field input[type=range]{padding:0;accent-color:#58d4b5}.field textarea{min-height:68px;resize:vertical}
button{border:1px solid rgba(255,255,255,.07);border-radius:9px;padding:10px 14px;font-size:13px;font-weight:700;cursor:pointer;color:#fff;background:#344a62;transition:transform .16s,filter .16s,box-shadow .16s}button:hover{filter:brightness(1.13);transform:translateY(-1px);box-shadow:0 6px 16px rgba(0,0,0,.2)}button:active{transform:translateY(0)}button:disabled{opacity:.48;cursor:not-allowed;transform:none;box-shadow:none}
.row{display:flex;flex-wrap:wrap;gap:9px;align-items:center;margin-top:13px}.primary{background:linear-gradient(135deg,#286fe0,#3c8ce9)}.good{background:linear-gradient(135deg,#117b62,#169d78)}.danger{background:linear-gradient(135deg,#a5324d,#c34a59)}.muted{background:#344256}.purple{background:linear-gradient(135deg,#6746a9,#815ac8)}
.layout{max-width:1280px;margin:auto;display:grid;grid-template-columns:minmax(0,1.55fr) minmax(300px,1fr);gap:16px;align-items:start}.previewPanel{min-width:0}.previewContainer{display:grid;grid-template-columns:1fr 1fr;gap:12px}.previewTitle{text-align:center;font-weight:bold;font-size:12px;margin:0 0 8px;color:#c9d9e8}canvas{display:block;width:100%;height:auto;border:1px solid #3d5a75;border-radius:10px;background:#000;touch-action:none;box-shadow:0 8px 20px rgba(0,0,0,.25)}
.layers{display:flex;flex-direction:column;gap:7px;max-height:220px;overflow:auto;padding:2px}.layerItem{display:flex;justify-content:space-between;align-items:center;gap:8px;padding:10px 11px;background:#0b1725;border:1px solid #2b3d51;border-radius:9px;cursor:pointer;transition:background .15s,border-color .15s}.layerItem:hover{background:#13263a}.layerItem.active{border-color:#58d4b5;background:rgba(36,111,96,.2);box-shadow:inset 0 0 0 1px rgba(88,212,181,.12)}
.small{font-size:11px;color:#9eafc2}.hint{font-size:12px;color:#9fb1c5;line-height:1.9;margin-top:9px}.status{max-width:1280px;min-height:44px;margin:14px auto 18px;padding:11px 15px;text-align:right;color:#d9e8f4;background:rgba(20,39,58,.92);border:1px solid #2e4861;border-right:4px solid var(--mint);border-radius:10px;box-shadow:0 8px 22px rgba(0,0,0,.15)}.pill{display:inline-block;background:#20384d;border:1px solid #36536c;border-radius:20px;padding:5px 10px;font-size:11px;color:#b8cce0}
#displaySize,#storageStatus{padding:9px 11px;border-radius:9px;background:#0b1927;border:1px solid #263d52}#storageStatus{color:#8edfc8}
@media(max-width:900px){.layout{grid-template-columns:1fr}.appHeader{padding:19px}}
@media(max-width:560px){body{padding:12px 10px 26px}.appHeader{padding:16px;border-radius:15px}.brandMark{width:36px;height:36px}.brandName{font-size:9px;letter-spacing:1px}.versionTag{font-size:10px;padding:4px 8px}.panel{padding:14px;border-radius:13px}.previewContainer{grid-template-columns:1fr 1fr;gap:8px}.row button{flex:1 1 auto}.status{font-size:12px}}
@media(max-width:380px){.previewContainer{grid-template-columns:1fr}}
</style>
</head>
<body>
<header class="appHeader">
 <div class="brandLine"><div class="brandMark">▦</div><div class="brandName">PADHANIS · DISPLAY STUDIO</div><span class="versionTag">نسخه ۴ · ذخیره‌سازی SD</span></div>
 <h1>استودیوی طراحی و کنترل نمایشگر ESP32</h1>
 <div class="sub">ساخت صحنه با لایه‌های متن، تصویر و ایموجی؛ تنظیم رنگ و افکت؛ پیش‌نمایش دقیق و ارسال مستقیم به نمایشگر TFT</div>
</header>

<div class="panel">
 <div class="panelTitle">۱) پس‌زمینه و کادر نمایشگر</div>
 <div class="grid">
  <div class="field"><label>تصویر پس‌زمینه</label><input id="fileInput" type="file" accept="image/*"></div>
  <div class="field"><label>X</label><input id="frameX" type="number" min="0" value="0"></div>
  <div class="field"><label>Y</label><input id="frameY" type="number" min="0" value="0"></div>
  <div class="field"><label>عرض کادر</label><input id="frameW" type="number" min="1" value="300"></div>
  <div class="field"><label>ارتفاع کادر</label><input id="frameH" type="number" min="1" value="240"></div>
 </div>
 <div id="displaySize" class="hint">در حال خواندن رزولوشن TFT...</div>
 <div class="hint" id="storageStatus">در حال بررسی کارت حافظه...</div>
 <div class="row">
  <button class="primary" id="zoomOut">Zoom −</button><button class="primary" id="zoomIn">Zoom +</button><button class="primary" id="rotate">چرخش ۹۰ درجه</button><button class="muted" id="center">مرکز تصویر</button><button class="muted" id="reset">بازنشانی</button>
 </div>
</div>

<div class="layout">
 <div class="panel previewPanel">
  <div class="panelTitle">۲) پیش‌نمایش صحنه</div>
  <div class="previewContainer">
   <div><div class="previewTitle" style="color:#60a5fa">پیش‌نمایش اصلی</div><canvas id="originalCanvas" width="300" height="240"></canvas></div>
   <div><div class="previewTitle" style="color:#4ade80">خروجی اصلاح‌شده TFT</div><canvas id="correctedCanvas" width="300" height="240"></canvas></div>
  </div>
  <div class="hint">برای جابه‌جایی، لایه را از فهرست انتخاب کن و روی پیش‌نمایش بکش. اگر هیچ لایه‌ای انتخاب نشده باشد، تصویر پس‌زمینه جابه‌جا می‌شود.</div>
  <div class="row"><button class="good" id="sendCurrent">ارسال تصویر فعلی به TFT</button><button class="purple" id="playTft">اجرای افکت روی TFT</button><button class="muted" id="stopAnim">توقف پیش‌نمایش</button></div>
  <div class="hint">برای حرکت لایه، آن را انتخاب کن و روی یکی از پیش‌نمایش‌ها بکش. در ارسال انیمیشن، فقط محدوده متحرک فرستاده می‌شود؛ سرعت نهایی به اندازه تصویر و کیفیت ارتباط Wi‑Fi بستگی دارد.</div><div class="small" id="animStats">فریم ارسالی: —</div>
 </div>

 <div>
  <div class="panel">
   <div class="panelTitle">۳) افزودن المان به صحنه</div>
   <div class="field"><label>متن جدید</label><textarea id="newText" placeholder="متن خود را بنویس..."></textarea></div>
   <div class="row"><button class="primary" id="addText">افزودن متن</button></div>
   <div class="grid" style="margin-top:10px">
    <div class="field"><label>ایموجی</label><input id="newEmoji" type="text" value="⭐" maxlength="12"></div>
    <div class="field"><label>تصویر / PNG شفاف</label><input id="overlayFile" type="file" accept="image/*"></div>
   </div>
   <div class="row"><button class="primary" id="addEmoji">افزودن ایموجی</button><button class="primary" id="addImage">افزودن تصویر</button></div>
   <div class="hint">PNG با پس‌زمینه شفاف در مرورگر حفظ می‌شود؛ هنگام ارسال، همه لایه‌ها روی پس‌زمینه ترکیب و به یک تصویر JPEG تبدیل می‌شوند.</div>
  </div>

  <div class="panel">
   <div class="panelTitle">۴) لایه‌ها</div>
   <div id="layerList" class="layers"><div class="small">هنوز المانی اضافه نشده است.</div></div>
   <div class="row"><button class="muted" id="showLayer">نمایش</button><button class="muted" id="hideLayer">پنهان‌کردن</button><button class="muted" id="layerUp">یک لایه جلو</button><button class="muted" id="layerDown">یک لایه عقب</button><button class="danger" id="deleteLayer">حذف لایه</button></div>
  </div>

  <div class="panel">
   <div class="panelTitle">۵) تنظیم المان انتخاب‌شده</div>
   <div class="grid">
    <div class="field"><label>متن</label><textarea id="propText"></textarea></div>
    <div class="field"><label>فونت</label><select id="propFont"><option value="Tahoma">Tahoma</option><option value="Arial">Arial</option><option value="Verdana">Verdana</option><option value="Georgia">Georgia</option><option value="Courier New">Courier New</option><option value="sans-serif">Sans-serif</option><option value="serif">Serif</option></select></div>
    <div class="field"><label>اندازه فونت (px)</label><input id="propSize" type="number" min="6" max="180" value="28"></div>
    <div class="field"><label>رنگ</label><input id="propColor" type="color" value="#ffffff"></div>
    <div class="field"><label>مختصات X</label><input id="propX" type="number" value="20"></div>
    <div class="field"><label>مختصات Y</label><input id="propY" type="number" value="50"></div>
    <div class="field"><label>عرض تصویر</label><input id="propW" type="number" min="1" value="80"></div>
    <div class="field"><label>ارتفاع تصویر</label><input id="propH" type="number" min="1" value="80"></div>
    <div class="field"><label>ضخامت متن</label><select id="propWeight"><option value="normal">معمولی</option><option value="bold">ضخیم</option></select></div>
    <div class="field"><label>تراز متن</label><select id="propAlign"><option value="left">چپ</option><option value="center">وسط</option><option value="right">راست</option></select></div>
    <div class="field"><label>شکل تصویر</label><select id="propShape"><option value="rect">مستطیل</option><option value="round">گوشه‌گرد</option><option value="circle">دایره / بیضی</option><option value="squircle">گوشه نرم</option></select></div>
    <div class="field"><label>گردی گوشه (px)</label><input id="propRadius" type="number" min="0" max="300" value="14"></div>
    <div class="field"><label>افکت لایه</label><select id="propEffect"><option value="none">بدون افکت</option><option value="shadow">سایه</option><option value="glow">درخشش</option><option value="outline">حاشیه</option></select></div>
    <div class="field"><label>رنگ افکت</label><input id="propEffectColor" type="color" value="#ffffff"></div>
    <div class="field"><label>شدت افکت</label><input id="propEffectAmount" type="number" min="0" max="40" value="8"></div>
   </div>
   <div class="row"><label class="small"><input id="propVisible" type="checkbox" checked> قابل مشاهده</label><label class="small"><input id="propBold" type="checkbox"> Bold</label><button class="good" id="applyProps">اعمال تغییرات</button></div>
   <div class="field" style="margin-top:10px"><label>افزودن فونت اختصاصی (TTF / OTF)</label><input id="fontFile" type="file" accept=".ttf,.otf,font/ttf,font/otf"></div>
  </div>

  <div class="panel">
   <div class="panelTitle">۶) انیمیشن‌های آماده</div>
   <div class="grid">
    <div class="field"><label>نوع افکت</label><select id="animationType">
     <option value="fade">۱. ظاهرشدن تدریجی</option><option value="left">۲. ورود از چپ</option><option value="right">۳. ورود از راست</option><option value="top">۴. ورود از بالا</option><option value="bottom">۵. ورود از پایین</option><option value="zoom">۶. بزرگ‌شدن</option><option value="zoomout">۷. کوچک‌شدن تا اندازه اصلی</option><option value="pop">۸. پرش (Pop)</option><option value="type">۹. تایپ حرف‌به‌حرف</option><option value="words">۱۰. نمایش کلمه‌به‌کلمه</option>
    </select></div>
    <div class="field"><label>مدت (میلی‌ثانیه)</label><input id="animationDuration" type="number" min="300" max="10000" step="100" value="1400"></div>
   </div>
   <div class="row"><button class="purple" id="previewAnim">پیش‌نمایش افکت</button><button class="muted" id="applyAnim">ذخیره افکت برای لایه</button></div>
   <div class="hint">افکت برای لایه انتخاب‌شده ذخیره می‌شود. در این نسخه هر بار افکت لایه انتخاب‌شده اجرا می‌شود؛ کنترل‌های شرطی و زنجیره‌سازی رویدادها مرحله بعدی توسعه محیط اسکرچ‌مانند هستند.</div>
  </div>

  <div class="panel">
   <div class="panelTitle">۷) تنظیمات رنگ خروجی</div>
   <div class="field"><label>حالت تصویر</label><select id="displayMode"><option value="normal">طبیعی</option><option value="vivid">زنده و اشباع</option><option value="warm">گرم</option><option value="cool">سرد</option><option value="mono">سیاه‌وسفید</option><option value="high">کنتراست زیاد</option><option value="soft">کنتراست نرم</option></select></div>
   <div class="field" style="margin-top:10px"><label>روشنایی پردازش تصویر: <span id="brightnessVal">100%</span></label><input id="brightness" type="range" min="40" max="160" value="100"></div>
   <div class="field" style="margin-top:10px"><label>کنتراست پردازش تصویر: <span id="contrastVal">100%</span></label><input id="contrast" type="range" min="40" max="180" value="100"></div>
   <div class="field" style="margin-top:10px"><label>اشباع رنگ: <span id="saturationVal">100%</span></label><input id="saturation" type="range" min="0" max="180" value="100"></div>
   <div class="hint">این تنظیمات رنگ پیکسل‌های خروجی را تغییر می‌دهند، نه ولتاژ نور پس‌زمینه یا کنتراست الکتریکی پنل TFT.</div>
  </div>
 </div>
</div>
<div id="status" class="status">در انتظار انتخاب تصویر...</div>

<script>
'use strict';
const $=id=>document.getElementById(id);
const originalCanvas=$('originalCanvas'), correctedCanvas=$('correctedCanvas');
const originalCtx=originalCanvas.getContext('2d'), correctedCtx=correctedCanvas.getContext('2d',{willReadFrequently:true});
let displayWidth=300,displayHeight=240,backgroundImage=new Image(),backgroundLoaded=false,backgroundUrl=null;
let patchCanvas=document.createElement('canvas'),patchCtx=patchCanvas.getContext('2d');
let scale=1,rotation=0,offsetX=0,offsetY=0,layers=[],selectedId=null,nextId=1,dragging=false,dragInfo=null,animationToken=0,customFontUrls=[],networkUploadBusy=false;
const statusText=$('status');
function status(s){statusText.textContent=s}
function num(id,def){const v=Number($(id).value);return Number.isFinite(v)?v:def}
function frame(){const w=Math.max(1,Math.min(displayWidth,num('frameW',displayWidth))),h=Math.max(1,Math.min(displayHeight,num('frameH',displayHeight)));return{x:Math.max(0,Math.min(displayWidth-w,num('frameX',0))),y:Math.max(0,Math.min(displayHeight-h,num('frameY',0))),width:w,height:h}}
function normalizeFrame(){const f=frame();$('frameX').value=f.x;$('frameY').value=f.y;$('frameW').value=f.width;$('frameH').value=f.height;$('frameX').max=displayWidth-f.width;$('frameY').max=displayHeight-f.height;drawBoth()}
function selected(){return layers.find(x=>x.id===selectedId)||null}
function loadDisplayInfo(){fetch('/display-info',{cache:'no-store'}).then(r=>{if(!r.ok)throw Error('HTTP '+r.status);return r.json()}).then(v=>{const w=Number(v.width),h=Number(v.height);if(!Number.isInteger(w)||!Number.isInteger(h)||w<1||h<1||w>1000||h>1000)throw Error('رزولوشن نامعتبر');displayWidth=w;displayHeight=h;[originalCanvas,correctedCanvas].forEach(c=>{c.width=w;c.height=h});$('frameW').value=w;$('frameH').value=h;$('frameX').value=0;$('frameY').value=0;$('displaySize').textContent='رزولوشن واقعی TFT: '+w+' × '+h+' پیکسل';normalizeFrame()}).catch(e=>{console.error(e);$('displaySize').textContent='خواندن رزولوشن ناموفق بود؛ پیش‌نمایش 300×240 استفاده می‌شود.'})}
function drawBackground(ctx){ctx.fillStyle='#000';ctx.fillRect(0,0,displayWidth,displayHeight);if(!backgroundLoaded)return;const f=frame(),base=Math.min(f.width/backgroundImage.width,f.height/backgroundImage.height);ctx.save();ctx.beginPath();ctx.rect(f.x,f.y,f.width,f.height);ctx.clip();ctx.translate(f.x+f.width/2+offsetX,f.y+f.height/2+offsetY);ctx.rotate(rotation*Math.PI/180);ctx.scale(base*scale,base*scale);ctx.drawImage(backgroundImage,-backgroundImage.width/2,-backgroundImage.height/2);ctx.restore()}
function easeOut(p){return 1-Math.pow(1-p,3)}
function effectState(layer,p){const type=layer.anim||'fade',q=easeOut(Math.max(0,Math.min(1,p)));let a=1,x=0,y=0,s=1;if(type==='fade')a=q;if(type==='left')x=-(1-q)*displayWidth*.35;if(type==='right')x=(1-q)*displayWidth*.35;if(type==='top')y=-(1-q)*displayHeight*.35;if(type==='bottom')y=(1-q)*displayHeight*.35;if(type==='zoom')s=.12+.88*q;if(type==='zoomout')s=1.8-.8*q;if(type==='pop')s=q<.78?(.15+1.12*(q/.78)):(1.27-.27*((q-.78)/.22));return{a,x,y,s}}
function wrapText(ctx,text,maxWidth){const lines=[];String(text).split('\n').forEach(part=>{const words=part.split(/\s+/);let line='';for(const word of words){const test=line?line+' '+word:word;if(line&&ctx.measureText(test).width>maxWidth){lines.push(line);line=word}else line=test}lines.push(line)});return lines}
function roundedPath(ctx,x,y,w,h,r){r=Math.max(0,Math.min(r,w/2,h/2));ctx.beginPath();ctx.moveTo(x+r,y);ctx.arcTo(x+w,y,x+w,y+h,r);ctx.arcTo(x+w,y+h,x,y+h,r);ctx.arcTo(x,y+h,x,y,r);ctx.arcTo(x,y,x+w,y,r);ctx.closePath()}
function drawLayer(ctx,l,progress=1){if(!l.visible)return;let p=progress;if(l.id!==selectedId)p=1;const st=effectState(l,p);if(l.anim==='type'&&l.kind==='text')l._renderText=String(l.text).slice(0,Math.ceil(String(l.text).length*p));else if(l.anim==='words'&&l.kind==='text'){const words=String(l.text).split(/\s+/);l._renderText=words.slice(0,Math.ceil(words.length*p)).join(' ')}else l._renderText=l.text;
ctx.save();ctx.globalAlpha=st.a;ctx.translate(l.x+st.x,l.y+st.y);ctx.scale(st.s,st.s);
const amount=Math.max(0,Math.min(40,Number(l.effectAmount)||0));if(l.effect==='shadow'){ctx.shadowColor=l.effectColor||'#000000';ctx.shadowBlur=amount;ctx.shadowOffsetX=amount*.35;ctx.shadowOffsetY=amount*.35}else if(l.effect==='glow'){ctx.shadowColor=l.effectColor||'#ffffff';ctx.shadowBlur=amount*1.6}else if(l.effect==='outline'){ctx.shadowColor=l.effectColor||'#ffffff';ctx.shadowBlur=amount*.35}
if(l.kind==='image'&&l.img){const w=l.w,h=l.h,x=-w/2,y=-h/2,shape=l.shape||'rect';ctx.save();if(shape==='circle'){ctx.beginPath();ctx.ellipse(0,0,w/2,h/2,0,0,Math.PI*2);ctx.clip()}else if(shape==='round'||shape==='squircle'){roundedPath(ctx,x,y,w,h,shape==='squircle'?Math.min(w,h)*.32:(l.radius??14));ctx.clip()}ctx.drawImage(l.img,x,y,w,h);ctx.restore();if(l.effect==='outline'){ctx.save();ctx.shadowBlur=0;ctx.strokeStyle=l.effectColor||'#ffffff';ctx.lineWidth=Math.max(1,amount/3);if(shape==='circle'){ctx.beginPath();ctx.ellipse(0,0,w/2,h/2,0,0,Math.PI*2);ctx.stroke()}else if(shape==='round'||shape==='squircle'){roundedPath(ctx,x,y,w,h,shape==='squircle'?Math.min(w,h)*.32:(l.radius??14));ctx.stroke()}else ctx.strokeRect(x,y,w,h);ctx.restore()}}
else{const size=l.size||28;ctx.font=(l.weight||'normal')+' '+size+'px "'+(l.font||'Tahoma')+'"';ctx.fillStyle=l.color||'#ffffff';ctx.textAlign=l.align||'center';ctx.textBaseline='middle';const txt=(l._renderText===undefined?l.text:l._renderText)||'';const lines=wrapText(ctx,txt,Math.max(20,l.maxWidth||displayWidth*.85));const lineH=size*1.25;if(l.effect==='outline'){ctx.shadowBlur=0;ctx.lineWidth=Math.max(1,amount/3);ctx.strokeStyle=l.effectColor||'#000000';lines.forEach((line,i)=>ctx.strokeText(line,0,(i-(lines.length-1)/2)*lineH))}lines.forEach((line,i)=>ctx.fillText(line,0,(i-(lines.length-1)/2)*lineH))}
ctx.restore()}
function renderScene(ctx,progress=1){drawBackground(ctx);layers.forEach(l=>drawLayer(ctx,l,progress))}
function applyColorMode(){const data=correctedCtx.getImageData(0,0,displayWidth,displayHeight),p=data.data,mode=$('displayMode').value;let bright=num('brightness',100)/100,contrast=num('contrast',100)/100,sat=num('saturation',100)/100;if(mode==='vivid')sat*=1.35;if(mode==='warm'){}if(mode==='cool'){}if(mode==='mono')sat=0;if(mode==='high')contrast*=1.35;if(mode==='soft')contrast*=.78;const factor=contrast;for(let i=0;i<p.length;i+=4){let r=p[i],g=p[i+1],b=p[i+2];const gray=.299*r+.587*g+.114*b;if(mode==='mono'){r=g=b=gray}else{r=gray+(r-gray)*sat;g=gray+(g-gray)*sat;b=gray+(b-gray)*sat}if(mode==='warm'){r*=1.08;b*=.92}if(mode==='cool'){r*=.92;b*=1.08}r=((r-128)*factor+128)*bright;g=((g-128)*factor+128)*bright;b=((b-128)*factor+128)*bright;p[i]=Math.max(0,Math.min(255,r));p[i+1]=Math.max(0,Math.min(255,g));p[i+2]=Math.max(0,Math.min(255,b))}correctedCtx.putImageData(data,0,0)}
function drawBoth(progress=1){renderScene(originalCtx,progress);renderScene(correctedCtx,progress);const d=correctedCtx.getImageData(0,0,displayWidth,displayHeight),p=d.data;for(let i=0;i<p.length;i+=4){const r=p[i];p[i]=p[i+2];p[i+2]=r}correctedCtx.putImageData(d,0,0);applyColorMode()}
function fitBackground(){if(!backgroundLoaded)return;scale=1;rotation=0;offsetX=0;offsetY=0;drawBoth()}
function refreshColorControls(){
  $('brightnessVal').textContent=$('brightness').value+'%';
  $('contrastVal').textContent=$('contrast').value+'%';
  $('saturationVal').textContent=$('saturation').value+'%';
}
['brightness','contrast','saturation'].forEach(id=>$(id).addEventListener('input',()=>{refreshColorControls();drawBoth()}));
$('displayMode').addEventListener('change',drawBoth);
refreshColorControls();
$('fileInput').addEventListener('change',()=>{const f=$('fileInput').files[0];if(!f)return;if(backgroundUrl)URL.revokeObjectURL(backgroundUrl);backgroundUrl=URL.createObjectURL(f);backgroundImage=new Image();backgroundImage.onload=()=>{backgroundLoaded=true;fitBackground();status('پس‌زمینه بارگذاری شد. حالا می‌توانی لایه‌ها را اضافه کنی.')} ;backgroundImage.onerror=()=>status('خواندن تصویر پس‌زمینه ناموفق بود.');backgroundImage.src=backgroundUrl});
['frameX','frameY','frameW','frameH'].forEach(id=>$(id).addEventListener('change',normalizeFrame));
$('zoomIn').onclick=()=>{scale=Math.min(20,scale*1.15);drawBoth()};$('zoomOut').onclick=()=>{scale=Math.max(.05,scale/1.15);drawBoth()};$('rotate').onclick=()=>{rotation=(rotation+90)%360;drawBoth()};$('center').onclick=()=>{offsetX=offsetY=0;drawBoth()};$('reset').onclick=()=>{fitBackground();$('frameX').value=0;$('frameY').value=0;$('frameW').value=displayWidth;$('frameH').value=displayHeight;normalizeFrame()};
function refreshLayers(){const box=$('layerList');box.innerHTML='';if(!layers.length){box.innerHTML='<div class="small">هنوز المانی اضافه نشده است.</div>';return}layers.forEach((l,i)=>{const b=document.createElement('div');b.className='layerItem'+(l.id===selectedId?' active':'');const name=document.createElement('span');name.textContent=(i+1)+'. '+(l.name||l.kind);const vis=document.createElement('span');vis.className='small';vis.textContent=l.visible?'نمایان':'پنهان';b.append(name,vis);b.onclick=()=>selectLayer(l.id);box.appendChild(b)})}
function selectLayer(id){selectedId=id;const l=selected();if(l){$('propText').value=l.kind==='image'?'(تصویر)':l.text;$('propFont').value=l.font||'Tahoma';$('propSize').value=l.size||28;$('propColor').value=l.color||'#ffffff';$('propX').value=Math.round(l.x);$('propY').value=Math.round(l.y);$('propW').value=l.w||80;$('propH').value=l.h||80;$('propWeight').value=l.weight||'normal';$('propAlign').value=l.align||'center';$('propShape').value=l.shape||'rect';$('propRadius').value=l.radius||14;$('propEffect').value=l.effect||'none';$('propEffectColor').value=l.effectColor||'#ffffff';$('propEffectAmount').value=l.effectAmount??8;$('propVisible').checked=l.visible;$('propBold').checked=(l.weight==='bold');$('animationType').value=l.anim||'fade';$('animationDuration').value=l.duration||1400}refreshLayers();drawBoth()}
function addLayer(l){l.id=nextId++;l.visible=true;l.anim='fade';l.x=l.x??displayWidth/2;l.y=l.y??displayHeight/2;layers.push(l);selectLayer(l.id);status('المان به صحنه اضافه شد.')}
$('addText').onclick=()=>{const t=$('newText').value.trim();if(!t){status('ابتدا متن را وارد کن.');return}addLayer({kind:'text',name:t.slice(0,18),text:t,font:'Tahoma',size:28,color:'#ffffff',weight:'normal',align:'center',maxWidth:displayWidth*.85})};
$('addEmoji').onclick=()=>{const t=$('newEmoji').value.trim();if(!t)return;addLayer({kind:'text',name:'ایموجی '+t,text:t,font:'Arial',size:42,color:'#ffffff',weight:'normal',align:'center',maxWidth:displayWidth*.9})};
let pendingOverlay=null, pendingOverlayUrl=null;$('overlayFile').addEventListener('change',()=>{const f=$('overlayFile').files[0];if(!f)return;if(pendingOverlayUrl)URL.revokeObjectURL(pendingOverlayUrl);pendingOverlayUrl=URL.createObjectURL(f);const im=new Image();im.onload=()=>{pendingOverlay=im;status('تصویر لایه آماده است؛ روی «افزودن تصویر» بزن.')} ;im.onerror=()=>status('فایل تصویر خوانده نشد.');im.src=pendingOverlayUrl});
$('addImage').onclick=()=>{if(!pendingOverlay){status('ابتدا فایل تصویر را انتخاب کن.');return}addLayer({kind:'image',name:'تصویر '+(layers.length+1),img:pendingOverlay,w:Math.min(100,pendingOverlay.width),h:Math.min(100,pendingOverlay.height)})};
$('applyProps').onclick=()=>{const l=selected();if(!l){status('ابتدا یک لایه انتخاب کن.');return}if(l.kind!=='image'){l.text=$('propText').value;l.font=$('propFont').value;l.size=Math.max(6,Math.min(180,num('propSize',28)));l.color=$('propColor').value;l.weight=$('propBold').checked?'bold':$('propWeight').value;l.align=$('propAlign').value}else{l.w=Math.max(1,num('propW',l.w));l.h=Math.max(1,num('propH',l.h));l.shape=$('propShape').value;l.radius=Math.max(0,Math.min(300,num('propRadius',14)))}l.effect=$('propEffect').value;l.effectColor=$('propEffectColor').value;l.effectAmount=Math.max(0,Math.min(40,num('propEffectAmount',8)));l.x=num('propX',l.x);l.y=num('propY',l.y);l.visible=$('propVisible').checked;refreshLayers();drawBoth();status('تنظیمات لایه اعمال شد.')};
$('showLayer').onclick=()=>{const l=selected();if(l){l.visible=true;$('propVisible').checked=true;refreshLayers();drawBoth()}};$('hideLayer').onclick=()=>{const l=selected();if(l){l.visible=false;$('propVisible').checked=false;refreshLayers();drawBoth()}};function moveLayer(delta){const i=layers.findIndex(l=>l.id===selectedId),j=i+delta;if(i<0||j<0||j>=layers.length)return;const [item]=layers.splice(i,1);layers.splice(j,0,item);refreshLayers();drawBoth()}$('layerUp').onclick=()=>moveLayer(1);$('layerDown').onclick=()=>moveLayer(-1);$('deleteLayer').onclick=()=>{if(!selected())return;layers=layers.filter(l=>l.id!==selectedId);selectedId=null;refreshLayers();drawBoth();status('لایه حذف شد.')};
$('fontFile').addEventListener('change',async()=>{const f=$('fontFile').files[0];if(!f)return;const family='UserFont'+Date.now(),url=URL.createObjectURL(f);try{const face=new FontFace(family,'url('+url+')');await face.load();document.fonts.add(face);customFontUrls.push(url);const op=document.createElement('option');op.value=family;op.textContent=family+' (اختصاصی)';$('propFont').appendChild(op);$('propFont').value=family;status('فونت اختصاصی در مرورگر بارگذاری شد.')}catch(e){URL.revokeObjectURL(url);status('بارگذاری فونت انجام نشد؛ فایل TTF یا OTF معتبر انتخاب کن.');console.error(e)}});
$('applyAnim').onclick=()=>{const l=selected();if(!l){status('ابتدا یک لایه انتخاب کن.');return}l.anim=$('animationType').value;l.duration=Math.max(300,Math.min(10000,num('animationDuration',1400)));status('افکت برای لایه انتخاب‌شده ذخیره شد.')};
function stopAnimation(){animationToken++;drawBoth(1)}
function canvasPoint(canvas,event){
  const r=canvas.getBoundingClientRect();
  return {x:(event.clientX-r.left)*(displayWidth/Math.max(1,r.width)),y:(event.clientY-r.top)*(displayHeight/Math.max(1,r.height))};
}
function attachCanvasDrag(canvas){
  canvas.addEventListener('pointerdown',event=>{
    if(event.pointerType==='mouse'&&event.button!==0)return;
    event.preventDefault();stopAnimation();
    const p=canvasPoint(canvas,event),layer=selected();
    dragging=true;dragInfo={pointerId:event.pointerId,canvas,lastX:p.x,lastY:p.y,mode:layer?'layer':'background',layerId:layer?layer.id:null};
    try{canvas.setPointerCapture(event.pointerId)}catch(_e){}
    status(layer?'در حال جابه‌جایی لایه انتخاب‌شده...':'در حال جابه‌جایی تصویر پس‌زمینه...');
  });
  canvas.addEventListener('pointermove',event=>{
    if(!dragging||!dragInfo||dragInfo.pointerId!==event.pointerId)return;
    const p=canvasPoint(canvas,event),dx=p.x-dragInfo.lastX,dy=p.y-dragInfo.lastY;
    if(dragInfo.mode==='layer'){
      const layer=layers.find(item=>item.id===dragInfo.layerId);if(!layer)return;
      layer.x+=dx;layer.y+=dy;$('propX').value=Math.round(layer.x);$('propY').value=Math.round(layer.y);
    }else{offsetX+=dx;offsetY+=dy;}
    dragInfo.lastX=p.x;dragInfo.lastY=p.y;drawBoth();
  });
  const finish=event=>{
    if(!dragInfo||dragInfo.pointerId!==event.pointerId)return;
    dragging=false;dragInfo=null;
    try{if(canvas.hasPointerCapture(event.pointerId))canvas.releasePointerCapture(event.pointerId)}catch(_e){}
    status('موقعیت صحنه به‌روزرسانی شد.');
  };
  canvas.addEventListener('pointerup',finish);canvas.addEventListener('pointercancel',finish);canvas.addEventListener('lostpointercapture',()=>{dragging=false;dragInfo=null});
}
[originalCanvas,correctedCanvas].forEach(attachCanvasDrag);
function layerPatchRect(l){let hw=50,hh=40;if(l.kind==='image'){hw=(l.w||80)*.95;hh=(l.h||80)*.95}else{const c=document.createElement('canvas').getContext('2d');c.font=(l.weight||'normal')+' '+(l.size||28)+'px "'+(l.font||'Tahoma')+'"';const lines=wrapText(c,l.text||'',l.maxWidth||displayWidth*.85);hw=Math.max(20,...lines.map(t=>c.measureText(t).width/2))+8;hh=Math.max(20,lines.length*(l.size||28)*.7)+8}const travelX=(l.anim==='left'||l.anim==='right')?displayWidth*.36:0,travelY=(l.anim==='top'||l.anim==='bottom')?displayHeight*.36:0,scaleMax=(l.anim==='zoomout'?1.85:(l.anim==='pop'?1.32:1.05));hw*=scaleMax;hh*=scaleMax;const x=Math.max(0,Math.floor(l.x-hw-travelX-3)),y=Math.max(0,Math.floor(l.y-hh-travelY-3)),right=Math.min(displayWidth,Math.ceil(l.x+hw+travelX+3)),bottom=Math.min(displayHeight,Math.ceil(l.y+hh+travelY+3));return{x,y,w:Math.max(1,right-x),h:Math.max(1,bottom-y)}}
async function uploadFrame(){
  if(!backgroundLoaded && layers.length===0) throw Error('ابتدا یک تصویر پس‌زمینه یا حداقل یک لایه اضافه کن.');
  if(networkUploadBusy) throw Error('یک ارسال دیگر هنوز در حال انجام است؛ چند لحظه صبر کن.');
  networkUploadBusy=true;
  try{
  drawBoth(1);
  status('در حال ساخت تصویر نهایی JPEG...');
  const blob=await new Promise(resolve=>correctedCanvas.toBlob(resolve,'image/jpeg',.90));
  if(!blob) throw Error('ساخت فایل JPEG ناموفق بود.');
  if(blob.size>512*1024) throw Error('حجم تصویر از سقف 512KB بیشتر است. کیفیت یا ابعاد تصویر را کاهش بده.');
  const fd=new FormData();
  fd.append('image',blob,'SCENE_EXPORT.jpg');
  status('در حال ارسال تصویر به ESP32 و ذخیره روی کارت SD... ('+Math.round(blob.size/1024)+' KB)');
    const response=await fetch('/image/upload',{method:'POST',body:fd,cache:'no-store'});
    const message=await response.text();
    if(!response.ok) throw Error(message||('HTTP '+response.status));
    refreshStorageInfo();
    return message;
  }finally{networkUploadBusy=false;}
}
function refreshStorageInfo(){
  fetch('/storage-info',{cache:'no-store'}).then(r=>r.json()).then(v=>{
    const el=$('storageStatus');
    if(!v.ready){el.textContent='کارت SD در دسترس نیست؛ ارسال مستقیم به TFT همچنان فعال است.';return;}
    const mb=n=> (n/1048576).toFixed(2)+' MB';
    el.textContent='کارت SD آماده است | فضای کل: '+mb(v.totalBytes)+' | استفاده‌شده: '+mb(v.usedBytes)+' | خالی: '+mb(v.freeBytes);
  }).catch(()=>{$('storageStatus').textContent='خواندن وضعیت کارت SD ناموفق بود.'});
}
async function uploadPatch(rect){
  if(networkUploadBusy)return false;
  networkUploadBusy=true;
  try{
  const r={x:Math.max(0,Math.floor(rect.x)),y:Math.max(0,Math.floor(rect.y)),w:Math.min(displayWidth-Math.max(0,Math.floor(rect.x)),Math.max(1,Math.ceil(rect.w))),h:Math.min(displayHeight-Math.max(0,Math.floor(rect.y)),Math.max(1,Math.ceil(rect.h)))};
  patchCanvas.width=r.w;patchCanvas.height=r.h;patchCtx.clearRect(0,0,r.w,r.h);patchCtx.drawImage(correctedCanvas,r.x,r.y,r.w,r.h,0,0,r.w,r.h);
  const blob=await new Promise(resolve=>patchCanvas.toBlob(resolve,'image/jpeg',.84));
  if(!blob)throw Error('ساخت فریم ناحیه‌ای ناموفق بود');
  if(blob.size>512*1024)throw Error('حجم ناحیه متحرک از سقف 512KB بیشتر است؛ ابعاد لایه را کوچک‌تر کن');
  const fd=new FormData();fd.append('image',blob,'DISPLAY_PATCH.jpg');
    const res=await fetch('/image/patch?x='+r.x+'&y='+r.y,{method:'POST',body:fd,cache:'no-store'});
    const txt=await res.text();if(!res.ok)throw Error(txt||'ارسال ناحیه ناموفق بود');return txt;
  }finally{networkUploadBusy=false;}
}
function waitFrame(){return new Promise(resolve=>requestAnimationFrame(resolve))}
async function previewAnimation(sendToTft=false){const l=selected();if(!l){status('ابتدا یک لایه انتخاب کن.');return}l.anim=$('animationType').value;l.duration=Math.max(300,Math.min(10000,num('animationDuration',1400)));const token=++animationToken,duration=l.duration,start=performance.now(),rect=layerPatchRect(l);let sent=0,last=0;status(sendToTft?'اجرای انیمیشن نرم با ارسال ناحیه‌ای...':'در حال پیش‌نمایش افکت...');try{while(token===animationToken){const now=performance.now(),p=Math.min(1,(now-start)/duration);drawBoth(p);if(sendToTft&&(now-last>=70||p===1)){if(networkUploadBusy){await waitFrame();continue}await uploadPatch(rect);last=performance.now();sent++;$('animStats').textContent='فریم‌های ناحیه‌ای ارسال‌شده: '+sent+' | محدوده: '+rect.w+'×'+rect.h}if(p>=1)break;await waitFrame()}if(token===animationToken){drawBoth(1);if(sendToTft)status('انیمیشن تمام شد؛ فقط ناحیه متحرک به‌روزرسانی شد.');else status('پیش‌نمایش افکت تمام شد.')}}catch(e){if(token===animationToken){animationToken++;status('خطای ارسال انیمیشن: '+e.message)}}}
$('previewAnim').onclick=()=>previewAnimation(false);$('playTft').onclick=()=>previewAnimation(true);$('stopAnim').onclick=stopAnimation;
$('sendCurrent').onclick=async()=>{try{stopAnimation();status('در حال ارسال صحنه به TFT...');const t=await uploadFrame();status(t)}catch(e){status('خطا در ارسال: '+e.message)}};
loadDisplayInfo();refreshStorageInfo();drawBoth();
</script>
</body>
</html>
)rawliteral";

// ============================================================
// WEB: MAIN PAGE
// ============================================================

void handleEditorPage()
{
  webServer.send(200, "text/html; charset=utf-8", MAIN_PAGE);
}

const char HUB_PAGE[] PROGMEM = R"hubhtml(
<!doctype html><html lang="fa" dir="rtl"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1,viewport-fit=cover"><meta name="theme-color" content="#0b1220"><title>ESP32 Control Center</title><style>
:root{color-scheme:dark;--bg:#0b1220;--panel:#111c30;--line:#263650;--muted:#9aabc4;--accent:#65d6b2;--blue:#77a9ff}*{box-sizing:border-box}body{margin:0;background:radial-gradient(1000px 500px at 85% -10%,#1d3556 0,transparent 65%),var(--bg);color:#edf4ff;font:15px Tahoma,Arial,sans-serif}.top{padding:18px clamp(14px,3vw,32px) 12px;display:flex;align-items:center;justify-content:space-between;gap:12px;flex-wrap:wrap}.brand{font-size:clamp(18px,3vw,25px);font-weight:800}.sub{color:var(--muted);font-size:12px;margin-top:5px}.tabs{display:flex;gap:8px;padding:0 clamp(14px,3vw,32px) 14px}.tab{border:1px solid var(--line);background:var(--panel);color:#cbd8ea;padding:11px 18px;border-radius:12px;font:inherit;cursor:pointer}.tab.active{background:linear-gradient(135deg,#1d735f,#205f86);border-color:#53c9a7;color:white;box-shadow:0 8px 26px #0005}.frame{height:calc(100dvh - 112px);min-height:520px;padding:0 clamp(8px,1.5vw,20px) 12px}.frame iframe{width:100%;height:100%;border:1px solid var(--line);border-radius:16px;background:#0b1220;display:none}.frame iframe.visible{display:block}.status{font-size:11px;color:var(--muted);padding:0 20px 10px}@media(max-width:600px){.top{padding-top:12px}.tabs{padding-bottom:10px}.tab{flex:1;padding:10px 6px}.frame{height:calc(100dvh - 105px);min-height:460px;padding:0 6px 8px}.frame iframe{border-radius:12px}}
</style></head><body><header class="top"><div><div class="brand">ESP32 · مرکز کنترل یکپارچه</div><div class="sub">ویرایشگر نمایشگر، پخش موسیقی و مدیریت کارت حافظه</div></div><div class="sub">دسترسی محلی · بدون اینترنت</div></header><nav class="tabs"><button class="tab active" data-page="editor">۱ · ویرایشگر نمایشگر</button><button class="tab" data-page="music">۲ · مرکز موسیقی</button></nav><main class="frame"><iframe id="editorFrame" class="visible" src="/editor" title="ویرایشگر نمایشگر"></iframe><iframe id="musicFrame" title="مرکز موسیقی" data-src="/music"></iframe></main><div class="status">برای عملکرد پایدار، هنگام پخش موسیقی از ارسال انیمیشن‌های سنگین یا آپلود هم‌زمان فایل بزرگ خودداری کنید.</div><script>
const editorFrame=document.getElementById('editorFrame'),musicFrame=document.getElementById('musicFrame'),tabs=[...document.querySelectorAll('.tab')];function show(p){if(p==='music'&&!musicFrame.src.endsWith('/music'))musicFrame.src=musicFrame.dataset.src;editorFrame.classList.toggle('visible',p==='editor');musicFrame.classList.toggle('visible',p==='music');tabs.forEach(b=>b.classList.toggle('active',b.dataset.page===p));history.replaceState(null,'','#'+p)}tabs.forEach(b=>b.addEventListener('click',()=>show(b.dataset.page)));if(location.hash==='#music')show('music');
</script></body></html>)hubhtml";
void handleHubRoot(){webServer.send_P(200,"text/html; charset=utf-8",HUB_PAGE);}

void handleDisplayInfo()
{
  String json = "{\"width\":" + String(tft.width()) +
                ",\"height\":" + String(tft.height()) + "}";
  webServer.send(200, "application/json", json);
}

// ============================================================
// WEB: STORAGE STATUS
// ============================================================
void handleStorageInfo()
{
  if (!sdReady)
  {
    webServer.send(200, "application/json", "{\"ready\":false,\"message\":\"SD card unavailable\"}");
    return;
  }

  uint64_t total = SD.cardSize();
  uint64_t used = SD.usedBytes();
  String json = "{\"ready\":true,\"totalBytes\":" + String((double)total, 0) +
                ",\"usedBytes\":" + String((double)used, 0) +
                ",\"freeBytes\":" + String((double)(total > used ? total-used : 0), 0) + "}";
  webServer.send(200, "application/json", json);
}

// ============================================================
// WEB: IMAGE UPLOAD
// ============================================================

int uploadResponseCode = 500;
String uploadResponseMessage = "UPLOAD NOT COMPLETED";

void processImageUpload(bool partial)
{
  HTTPUpload& upload =
    webServer.upload();

  // ----------------------------------------------------------
  // Upload started
  // ----------------------------------------------------------

  if (
    upload.status ==
    UPLOAD_FILE_START
  )
  {
    Serial.println(
      "[WEB] Upload started"
    );

    freeJpegBuffer();
    uploadBufferError = false;
    sdWriteError = false;
    savedAssetPath = "";
    uploadResponseCode = 500;
    uploadResponseMessage = "UPLOAD NOT COMPLETED";

    if (!partial && sdReady)
    {
      savedAssetPath = createAssetFilename();
      uploadFile = SD.open(savedAssetPath, FILE_WRITE);
      if (!uploadFile)
      {
        sdWriteError = true;
        Serial.println("[SD] Could not open asset file for writing.");
      }
      else
      {
        Serial.print("[SD] Saving incoming image: ");
        Serial.println(savedAssetPath);
      }
    }

    bool ok =
      reserveJpegBuffer(
        upload.totalSize
      );

    if (!ok)
    {
      uploadBufferError = true;
      Serial.println(
        "[WEB] Initial buffer allocation failed"
      );
    }

    return;
  }

  // ----------------------------------------------------------
  // Upload data
  // ----------------------------------------------------------

  if (
    upload.status ==
    UPLOAD_FILE_WRITE
  )
  {
    if (uploadBufferError) return;

    size_t required =
      jpgSize +
      upload.currentSize;

    if (
      required >
      MAX_JPEG_SIZE
    )
    {
      Serial.println(
        "[WEB] JPEG too large"
      );
      uploadBufferError = true;
      return;
    }

    if (
      !reserveJpegBuffer(
        required
      )
    )
    {
      Serial.println(
        "[WEB] RAM allocation failed"
      );
      uploadBufferError = true;
      return;
    }

    if (!partial && sdReady && uploadFile)
    {
      size_t written = uploadFile.write(upload.buf, upload.currentSize);
      if (written != upload.currentSize)
      {
        sdWriteError = true;
        Serial.println("[SD] Write error while saving image.");
      }
    }

    memcpy(
      jpgBuffer + jpgSize,
      upload.buf,
      upload.currentSize
    );

    jpgSize +=
      upload.currentSize;

    return;
  }

  // ----------------------------------------------------------
  // Upload finished
  // ----------------------------------------------------------

  if (
    upload.status ==
    UPLOAD_FILE_END
  )
  {
    if (uploadFile)
    {
      uploadFile.flush();
      uploadFile.close();
    }

    Serial.print(
      "[WEB] Upload complete: "
    );

    Serial.print(
      jpgSize
    );

    Serial.println(
      " bytes"
    );

    if (uploadBufferError || jpgBuffer == nullptr || jpgSize == 0)
    {
      uploadResponseCode = 500;
      uploadResponseMessage = "UPLOAD ERROR: not enough free ESP32 RAM; reduce image dimensions or JPEG quality";
      if (sdReady && savedAssetPath.length() && SD.exists(savedAssetPath)) SD.remove(savedAssetPath);
      freeJpegBuffer();
      return;
    }

    bool result = partial ? drawRamJpegAt((int16_t)webServer.arg("x").toInt(), (int16_t)webServer.arg("y").toInt()) : drawRamJpeg();

    if (result)
    {
      String message = partial ? "PARTIAL REGION UPDATED" : "IMAGE DISPLAYED ON TFT";
      if (!partial)
      {
        if (sdReady && !sdWriteError && savedAssetPath.length())
          message += " | SAVED TO SD: " + savedAssetPath;
        else if (!sdReady)
          message += " | SD NOT READY: image was displayed but not saved";
        else
        {
          message += " | SD SAVE ERROR: image was displayed but could not be saved";
          if (savedAssetPath.length() && SD.exists(savedAssetPath)) SD.remove(savedAssetPath);
        }
      }
      uploadResponseCode = 200;
      uploadResponseMessage = message;
    }
    else
    {
      if (!partial && sdReady && savedAssetPath.length() && SD.exists(savedAssetPath)) SD.remove(savedAssetPath);
      uploadResponseCode = 500;
      uploadResponseMessage = "IMAGE DECODE/DISPLAY ERROR";
    }

    return;
  }

  // ----------------------------------------------------------
  // Upload aborted
  // ----------------------------------------------------------

  if (
    upload.status ==
    UPLOAD_FILE_ABORTED
  )
  {
    Serial.println(
      "[WEB] Upload aborted"
    );

    if (uploadFile) uploadFile.close();
    if (sdReady && savedAssetPath.length() && SD.exists(savedAssetPath)) SD.remove(savedAssetPath);
    freeJpegBuffer();
    uploadResponseCode = 400;
    uploadResponseMessage = "UPLOAD ABORTED";

    return;
  }
}

void handleImageUpload() { processImageUpload(false); }
void handlePatchUpload() { processImageUpload(true); }
void handleImageUploadDone() { webServer.send(uploadResponseCode, "text/plain", uploadResponseMessage); }
void handlePatchUploadDone() { webServer.send(uploadResponseCode, "text/plain", uploadResponseMessage); }

// ============================================================
// WEB SERVER SETUP
// ============================================================

void setupWebServer()
{
  webServer.on("/", HTTP_GET, handleHubRoot);
  webServer.on("/editor", HTTP_GET, handleEditorPage);

  webServer.on(
    "/display-info",
    HTTP_GET,
    handleDisplayInfo
  );

  webServer.on(
    "/storage-info",
    HTTP_GET,
    handleStorageInfo
  );

  webServer.on(
    "/image/patch",
    HTTP_POST,
    handlePatchUploadDone,
    handlePatchUpload
  );

  webServer.on(
    "/image/upload",
    HTTP_POST,
    handleImageUploadDone,
    handleImageUpload
  );


  // Music player routes share the same HTTP server and AP as the editor.
  webServer.on("/music", HTTP_GET, handleMusicRoot);
  webServer.on("/play", HTTP_GET, handlePlay);
  webServer.on("/pause", HTTP_GET, handlePause);
  webServer.on("/stop", HTTP_GET, handleStop);
  webServer.on("/next", HTTP_GET, handleNext);
  webServer.on("/prev", HTTP_GET, handlePrevious);
  webServer.on("/playfile", HTTP_GET, handlePlayFile);
  webServer.on("/folder", HTTP_GET, handleFolder);
  webServer.on("/mode", HTTP_GET, handleMode);
  webServer.on("/volume", HTTP_GET, handleVolume);
  webServer.on("/delete", HTTP_GET, handleDelete);
  webServer.on("/upload", HTTP_POST, handleUploadDone, handleUpload);
  webServer.on("/eq", HTTP_GET, handleEQ);
  webServer.on("/seek", HTTP_GET, handleSeek);
  webServer.on("/api/status", HTTP_GET, handleApiStatus);
  webServer.on("/api/list", HTTP_GET, handleApiList);
  webServer.on("/api/time", HTTP_GET, handleApiTime);
  webServer.on("/api/alarms", HTTP_GET, handleApiAlarms);
  webServer.on("/api/mp3", HTTP_GET, handleApiMp3);
  webServer.on("/download", HTTP_GET, handleDownload);
  webServer.on("/rename", HTTP_GET, handleRename);
  webServer.on("/copy", HTTP_GET, handleCopy);
  webServer.on("/move", HTTP_GET, handleMove);
  webServer.on("/mkdir", HTTP_GET, handleMakeFolder);
  webServer.on("/rmdir", HTTP_GET, handleRemoveFolder);
  webServer.on("/clock", HTTP_POST, handleClockPost);
  webServer.on("/alarm/add", HTTP_POST, handleAlarmAdd);
  webServer.on("/alarm/delete", HTTP_POST, handleAlarmDelete);
  webServer.on("/alarm/toggle", HTTP_POST, handleAlarmToggle);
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

void restoreTftEditorImage(){
  musicUiVisible=false;
  if(jpgBuffer && jpgSize) { if(!drawRamJpeg()) { tft.fillScreen(TFT_BLACK); } }
  else tft.fillScreen(TFT_BLACK);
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
  if(sdReady) buildPlaylist();
  if(playlistCount>0) currentIndex=0;
  Serial.printf("[AUDIO] I2S pins BCLK=%d LRC=%d DOUT=%d | %d MP3 files\n",I2S_BCLK,I2S_LRC,I2S_DOUT,playlistCount);
}

void togglePlayPause(){
  if(playing && mp3){ if(audioOutput)audioOutput->stop(); paused=true;playing=false;Serial.println("[JOY] PAUSE"); }
  else if(paused){ if(audioOutput && audioOutput->begin()){paused=false;playing=true;Serial.println("[JOY] RESUME");} }
  else if(currentIndex>=0 && currentIndex<playlistCount){ playCurrent(); }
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
      if(dir==2 && playlistCount>0)musicUiSelection=(musicUiSelection-1+playlistCount)%playlistCount;
      else if(dir==3 && playlistCount>0)musicUiSelection=(musicUiSelection+1)%playlistCount;
      else if(dir==-1){requestedVolumeGain=constrain(volumeGain-0.05f,0.0f,3.0f);volumeChangePending=true;}
      else if(dir==1){requestedVolumeGain=constrain(volumeGain+0.05f,0.0f,3.0f);volumeChangePending=true;}
      drawMusicTftScreen(true);
    }else{
      if(dir==2 && playlistCount>0){currentIndex=(currentIndex-1+playlistCount)%playlistCount;playCurrent();}
      else if(dir==3 && playlistCount>0){currentIndex=(currentIndex+1)%playlistCount;playCurrent();}
      else if(dir==-1){requestedVolumeGain=constrain(volumeGain-0.05f,0.0f,3.0f);volumeChangePending=true;}
      else if(dir==1){requestedVolumeGain=constrain(volumeGain+0.05f,0.0f,3.0f);volumeChangePending=true;}
    }
    Serial.printf("[JOY] dir=%d x=%d y=%d\n",dir,x,y);
  }} else if(!dir){joyCandidateDirection=0;joyCandidateSinceMs=0;}
  bool swDown=digitalRead(JOY_SW_PIN)==LOW;
  if(swDown&&!joySwitchWasDown){joyButtonDownAt=now;joyButtonHandled=false;}
  if(swDown&&!joyButtonHandled&&now-joyButtonDownAt>=850){joyButtonHandled=true; if(musicUiVisible){restoreTftEditorImage();Serial.println("[JOY] Music menu closed");}else{musicUiVisible=true;if(currentIndex<0&&playlistCount>0)currentIndex=0;musicUiSelection=max(0,currentIndex);drawMusicTftScreen(true);Serial.println("[JOY] Music menu opened");}}
  if(!swDown&&joySwitchWasDown&&!joyButtonHandled&&now-joyButtonDownAt>35){
    if(musicUiVisible && musicUiSelection>=0 && musicUiSelection<playlistCount){
      if(currentIndex!=musicUiSelection || currentTrack!=playlist[musicUiSelection]){currentIndex=musicUiSelection;playCurrent();}
      else togglePlayPause();
      drawMusicTftScreen(true);
    } else togglePlayPause();
  }
  joySwitchWasDown=swDown;
  if(musicUiVisible)drawMusicTftScreen(false);
#endif
}

void serviceAudio(){
  if(volumeChangePending){volumeGain=requestedVolumeGain;if(audioOutput)audioOutput->SetGain(volumeGain);volumeChangePending=false;}
  if(eqChangePending){eqBass=requestedBass;eqMid=requestedMid;eqTreble=requestedTreble;if(audioOutput)audioOutput->SetEQ(eqBass,eqMid,eqTreble);eqChangePending=false;saveEQSettings();}
  if(!uploadActive&&playing&&!paused&&mp3){
    if(!mp3->isRunning()){
      Serial.println("[AUDIO] Decoder stopped unexpectedly");
      if(!audioRecoveryUsed&&currentTrack.length()&&SD.exists(currentTrack)){
        String p=currentTrack;uint32_t pos=seekBaseMs;if(trackDurationMs)pos+=millis()-trackStartedMs;if(trackDurationMs&&pos>=trackDurationMs)pos=trackDurationMs>1500?trackDurationMs-1500:0;
        File f=SD.open(p,FILE_READ);uint32_t sz=f?f.size():0;if(f)f.close();uint32_t seek=(sz&&trackDurationMs)?(uint32_t)(((uint64_t)pos*sz)/trackDurationMs):0;
        audioRecoveryUsed=true;audioRecoveryStartInProgress=true;bool ok=startTrack(p,seek);audioRecoveryStartInProgress=false;if(!ok)stopAudio(true);
      }else stopAudio(true);
    }else if(!mp3->loop()){audioRecoveryUsed=false;trackFinished();}
  }
  checkAlarms();
  if(rtcAvailable&&millis()-lastRtcRefresh>60000){lastRtcRefresh=millis();DateTime rt=rtc.now();setSystemClockFromDateTime(rt);clockValid=true;}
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
    " ESP32 TFT DISPLAY EDITOR V4 - SD ASSET STORAGE"
  );

  Serial.println(
    " SD ASSET STORAGE ENABLED"
  );

  Serial.println(
    " R <-> B CORRECTION IN WEB"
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

  Serial.println(
    "[READY] Connect to WiFi:"
  );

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
  serviceAudio();
  webServer.handleClient();
  processJoystick();
  serviceAudio();
  // Keep the decoder responsive; yield only briefly for Wi-Fi/RTOS tasks.
  delay(0);
}
