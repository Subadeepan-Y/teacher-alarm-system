#include <Arduino.h>
#include <SPI.h>
#include <TFT_eSPI.h>
#include <XPT2046_Touchscreen.h>
#include <Preferences.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <ArduinoJson.h>
#include <WebSocketsClient.h>
#include <esp_heap_caps.h>
#include <time.h>
#include <sys/time.h>

#define API_HOST "https://teacheralertsystem.vercel.app"
#define SUPABASE_URL "https://vspjvhbrhtjkgieucoiy.supabase.co"
#define SUPABASE_KEY "eyJhbGciOiJIUzI1NiIsInR5cCI6IkpXVCJ9.eyJpc3MiOiJzdXBhYmFzZSIsInJlZiI6InZzcGp2aGJyaHRqa2dpZXVjb2l5Iiwicm9sZSI6ImFub24iLCJpYXQiOjE3ODMwNjk3ODgsImV4cCI6MjA5ODY0NTc4OH0.HZUxHDUM2_0hDwaQ1M22fIBusrYgLdcpzP9cBABKOBM"
#define SUPABASE_WS_HOST "vspjvhbrhtjkgieucoiy.supabase.co"
#define SUPABASE_WS_PATH "/realtime/v1/websocket?apikey=eyJhbGciOiJIUzI1NiIsInR5cCI6IkpXVCJ9.eyJpc3MiOiJzdXBhYmFzZSIsInJlZiI6InZzcGp2aGJyaHRqa2dpZXVjb2l5Iiwicm9sZSI6ImFub24iLCJpYXQiOjE3ODMwNjk3ODgsImV4cCI6MjA5ODY0NTc4OH0.HZUxHDUM2_0hDwaQ1M22fIBusrYgLdcpzP9cBABKOBM"

// Realtime stays ON: it was verified delivering pushes. The shared, reused
// TLS client below is the real robustness fix (no repeated 40KB handshakes),
// and the heap diagnostics let us prove whether two TLS sessions ever starve
// the poll. 4s poll is the guaranteed fallback so edits always converge.
#define USE_REALTIME 0
#define POLL_MS 4000UL

#define XPT_CLK   25
#define XPT_MOSI  32
#define XPT_MISO  39
#define XPT_CS    33
#define XPT_IRQ   36

TFT_eSPI tft;
XPT2046_Touchscreen touch(XPT_CS, XPT_IRQ);

#define C_BG      0x0000
#define C_SURF    0x1082
#define C_CARD    0x18A4
#define C_ACCENT  0xF8A0
#define C_WHITE   0xFFFF
#define C_MUTED   0xA534
#define C_DIM     0x6B6D
#define C_DARKER  0x2108
#define C_GREEN   0x07E0
#define C_RED     0xF800

const char* D[7]={"Sun","Mon","Tue","Wed","Thu","Fri","Sat"};
const char* TIMES_AM[12]={
  "9:20-10:00","10:00-10:40","10:40-10:50","10:50-11:30",
  "11:30-12:10","12:10-12:50","12:50-1:20","1:20-2:00",
  "2:00-2:40","2:40-2:50","2:50-3:30","4:00-5:10"
};
const char* TYPES_AM[12]={
  "period","period","break","period","period","period",
  "lunch","period","period","break","period","period"
};
const char* TIMES_PR[12]={
  "9:20-10:00","10:00-10:40","10:40-10:50","10:50-11:30",
  "11:30-12:10","12:10-12:40","12:40-1:20","1:20-2:00",
  "2:00-2:10","2:10-2:50","2:50-3:30","4:00-5:10"
};
const char* TYPES_PR[12]={
  "period","period","break","period","period","lunch",
  "period","period","break","period","period","period"
};
#define TIMES (cat?TIMES_PR:TIMES_AM)
#define TYPES (cat?TYPES_PR:TYPES_AM)
int cat=0;
const int PC=12;
String subs[12]={};
int cDay=1,cH=8,cM=0,cS=0;
unsigned long bootMs=0;

// ---- network / cloud state -------------------------------------------------
// Anything touched by BOTH the UI loop (core 1) and the network task (core 0)
// is volatile, and the shared string buffer is guarded by dataMux.
bool netOK=false, cloudOK=false;
volatile bool timeOK=false;        // true once NTP has given us a real clock
String cloudSubs[12]={};           // guarded by dataMux
int cloudDay=-1;
volatile bool applyPending=false;  // net task fetched something new
volatile bool cloudChanged=false;  // UI should redraw
volatile bool needRefresh=true;    // ask net task to fetch right now
volatile uint16_t dirtySlotsMask=0;   // bit i = subs[i] has un-synced local edit
volatile uint16_t dirtyPresentMask=0; // bit i = present[i] has un-synced local mark
volatile int cloudCat=-1;             // structure from server (0=secondary, 1=primary)
volatile bool rtUp=false;          // realtime channel actually subscribed
unsigned long lastFetch=0;
unsigned long rtHbMs=0;
WebSocketsClient ws;
// ONE TLS client for the whole program, reused across polls. The old code
// built a fresh WiFiClientSecure on the stack every 15s, which meant a full
// ~40KB handshake each time - slow, and fatal once the websocket held its own.
WiFiClientSecure g_sec;
HTTPClient g_http;
bool g_httpReady=false;
int fetchFails=0;
SemaphoreHandle_t dataMux=nullptr;
TaskHandle_t netTaskH=nullptr;

// Upload queue: the UI thread only enqueues, the net task does the blocking
// HTTPS work, so a save never freezes the screen.
struct UpJob{int idx;bool structure;};
QueueHandle_t upQ=nullptr;
QueueHandle_t presentQ=nullptr;     // period index to mark "present" today

#define TZ_OFFSET_SEC 19800        // IST = UTC+5:30
#define NTP_A "pool.ntp.org"
#define NTP_B "time.google.com"
#define NTP_C "time.cloudflare.com"

enum Sc{SC_W,SC_D,SC_E,SC_K,SC_WIFI};
Sc sc=SC_W;
int eI=-1;String kB;bool kEditTid=false;
bool capsMode=true;   // on-screen keyboard uppercase/lowercase toggle

bool alarmOn=false, alarmBlink=false, alarmBlinkState=false;
bool alarmDrawn=false;
String alarmSubj="";
unsigned long alarmStart=0, blinkMs=0;
int lastPeriod=-1;
unsigned long testAlarmMs=0;        // sample-alarm timer (0 = off); fires regardless of period
String testAlarmSubj="XI-A";
bool present[12]={};                // UI-thread copy: which periods are marked "present" today
bool cloudPresent[12]={};           // guarded by dataMux, filled by the network task
bool presentPrompt=false;           // persistent "I have entered" prompt shown after the first alert
bool promptDrawn=false;
bool alarmOnPrev=false;

Preferences pr;
Preferences touchPrefs;
char buf[48];

struct Rect {
  int16_t x, y, w, h;
  bool contains(int16_t px, int16_t py) const {
    return px >= x && px < x + w && py >= y && py < y + h;
  }
};

static void rB(int x,int y,int w,int h,int r,uint16_t c){tft.fillRoundRect(x,y,w,h,r,c);}
static void dB(int x,int y,int w,int h,int r,uint16_t c){tft.drawRoundRect(x,y,w,h,r,c);}

bool touchWasDown = false;

static const Rect CANCEL_RECT = {8, 201, 120, 28};
static const Rect DONE_RECT   = {192, 201, 120, 28};
static const Rect BKSP_RECT   = {253, 169, 66, 24};
static const Rect CAT_P_RECT  = {206, 5, 50, 20};
static const Rect CAT_M_RECT  = {258, 5, 58, 20};
static const Rect TID_RECT    = {140, 5, 58, 20};
static const Rect REFRESH_RECT = {176, 222, 44, 16};
static const Rect EDIT_RECT    = {226, 222, 56, 16};
static const Rect TEST_RECT    = {178, 4, 44, 22};
static const Rect PRESENT_RECT   = {40, 108, 240, 52};    // "I have entered" on the prompt screen
static const Rect PROMPT_BACK_RECT = {130, 180, 60, 28};  // Back to the timetable
static const Rect ED_REFRESH_RECT = {64, 5, 44, 22};
static const Rect WIFI_DASH_RECT = {4, 222, 44, 16};
static const Rect WIFI_BACK_RECT = {4, 6, 56, 22};
static const Rect WIFI_SCAN_RECT = {256, 6, 60, 22};
float calA=0.14199,calB=0.06010,calC=-224.7;
float calD=0.03270,calE=0.10265,calF=-150.3;

int toMin(const char*s){int h=0,m=0,c=-1;for(int i=0;s[i];i++){if(s[i]==':'){c=i;break;}}if(c<0)return 0;for(int i=0;i<c;i++)h=h*10+(s[i]-'0');for(int i=c+1;s[i];i++)m=m*10+(s[i]-'0');return h*60+m;}
int sMin(int i){const char*t=TIMES[i];int d=-1;for(int j=0;t[j];j++){if(t[j]=='-'){d=j;break;}}if(d<0)return 0;char b[8];int l=d<6?d:6;for(int j=0;j<l;j++)b[j]=t[j];b[l]=0;return toMin(b);}
int eMin(int i){const char*t=TIMES[i];int d=-1;for(int j=0;t[j];j++){if(t[j]=='-'){d=j;break;}}if(d<0)return 0;return toMin(t+d+1);}
int cPer(){int n=cH*60+cM;for(int i=0;i<PC;i++){int s=sMin(i),e=eMin(i);if(e<s)e+=720;if(n>=s&&n<e)return i;}return -1;}
int pNum(int i){int n=0;for(int k=0;k<i;k++){if(strcmp(TYPES[k],"period")==0)n++;}return n+1;}
String sName(int i){if(strcmp(TYPES[i],"break")==0)return"Break";if(strcmp(TYPES[i],"lunch")==0)return"Lunch";if(subs[i].length()==0)return"Free";return subs[i];}
void tick(){unsigned long e=(millis()-bootMs)/1000;int tm=8*60+e/60;int d=tm/(24*60);tm%=24*60;cDay=(1+d)%7;cH=tm/60;cM=tm%60;}
String teacherId="";
// On-device WiFi setup state (scan results + selected network editing).
bool wifiBusy=false;
bool wifiScanning=false;
bool kWifiPass=false;
String wSelSsid="";
String wNet[24]; int wRssi[24]; bool wSec[24]; bool wSaved[24]; int wCount=0;
String wifiMsg=""; unsigned long wifiMsgUntil=0;
// Saved WiFi networks ("ssid:pass,ssid:pass") remembered across reboots.
String wifiSaved="";

void loadS(){pr.begin("tt",false);String a=pr.getString("s","");cat=pr.getInt("cat",0);teacherId=pr.getString("tid","");wifiSaved=pr.getString("wl","");dirtySlotsMask=(uint16_t)pr.getUShort("dsm",0);dirtyPresentMask=(uint16_t)pr.getUShort("dpm",0);pr.end();for(int i=0;i<PC;i++)subs[i]="";if(a.length()==0)return;int p=0;for(int i=0;i<PC;i++){int c=a.indexOf(',',p);if(c<0){subs[i]=a.substring(p);break;}subs[i]=a.substring(p,c);p=c+1;}}
void saveS(){String a;for(int i=0;i<PC;i++){if(i>0)a+=',';a+=subs[i];}pr.begin("tt",false);pr.putString("s",a);pr.putInt("cat",cat);pr.putString("tid",teacherId);pr.putString("wl",wifiSaved);pr.putUShort("dsm",dirtySlotsMask);pr.putUShort("dpm",dirtyPresentMask);pr.end();}

String wifiPassFor(const char* ssid){
  String s=wifiSaved; int p=0;
  while(p<=s.length()){
    int c=s.indexOf(',',p);
    String e=(c<0)?s.substring(p):s.substring(p,c);
    int sep=e.indexOf(':');
    if(sep>0 && e.substring(0,sep)==String(ssid)) return e.substring(sep+1);
    if(c<0)break; p=c+1;
  }
  return "";
}

int wifiSavedCount(){
  int k=0; String s=wifiSaved; int p=0;
  while(p<=s.length()){
    int c=s.indexOf(',',p);
    String e=(c<0)?s.substring(p):s.substring(p,c);
    if(e.indexOf(':')>0) k++;
    if(c<0)break; p=c+1;
  }
  return k;
}

bool wifiSavedEntry(int n, String &ssid, String &pass){
  String s=wifiSaved; int p=0; int k=0;
  while(p<=s.length()){
    int c=s.indexOf(',',p);
    String e=(c<0)?s.substring(p):s.substring(p,c);
    int sep=e.indexOf(':');
    if(sep>0){
      if(k==n){ ssid=e.substring(0,sep); pass=e.substring(sep+1); return true; }
      k++;
    }
    if(c<0)break; p=c+1;
  }
  return false;
}

void wifiSaveNetwork(const char* ssid, const char* pass){
  if(!ssid||!*ssid)return;
  String ns=""; String s=wifiSaved; int p=0; int cnt=0;
  while(p<=s.length()){
    int c=s.indexOf(',',p);
    String e=(c<0)?s.substring(p):s.substring(p,c);
    int sep=e.indexOf(':');
    if(e.length()>0 && (sep<0 || e.substring(0,sep)!=String(ssid)) && cnt<5){
      if(ns.length())ns+=','; ns+=e; cnt++;
    }
    if(c<0)break; p=c+1;
  }
  if(cnt<5){ if(ns.length())ns+=','; ns+=String(ssid)+":"+String(pass); }
  wifiSaved=ns;
  pr.begin("tt",false); pr.putString("wl",wifiSaved); pr.end();
}

bool wifiHasSaved(const char* ssid){
  if(!ssid||!*ssid)return false;
  String s=wifiSaved; int p=0;
  while(p<=s.length()){
    int c=s.indexOf(',',p);
    String e=(c<0)?s.substring(p):s.substring(p,c);
    int sep=e.indexOf(':');
    if(sep>0 && e.substring(0,sep)==String(ssid)) return true;
    if(c<0)break; p=c+1;
  }
  return false;
}

void wifiForgetNetwork(const char* ssid){
  if(!ssid||!*ssid)return;
  String ns=""; String s=wifiSaved; int p=0;
  while(p<=s.length()){
    int c=s.indexOf(',',p);
    String e=(c<0)?s.substring(p):s.substring(p,c);
    int sep=e.indexOf(':');
    if(e.length()>0 && (sep<0 || e.substring(0,sep)!=String(ssid))){
      if(ns.length())ns+=','; ns+=e;
    }
    if(c<0)break; p=c+1;
  }
  wifiSaved=ns;
  pr.begin("tt",false); pr.putString("wl",wifiSaved); pr.end();
}

// Primary + fallback networks. "for testing" is intentionally first. On every
// reconnect cycle the hardcoded list is tried first, round-robin, for up to
// 60s; saved touchscreen/browser networks are used only after that.
const char* WIFI_SSID[] = {"for testing", "A .RAJI", "Galaxy 24FE", "Subadeepan"};
const char* WIFI_PASS[] = {"deepan2010", "4257221661", "9842256494", "deepan2010"};
const int WIFI_NETS = 4;

// Fixed LAN address for the "for testing" network, so the browser manager URL
// never changes. Every other network keeps DHCP so hotspots/roaming still work.
const char* WM_STATIC_SSID = "for testing";
const IPAddress WM_STATIC_IP(192,168,1,99);
const IPAddress WM_STATIC_GW(192,168,1,1);
const IPAddress WM_STATIC_MASK(255,255,255,0);
const IPAddress WM_STATIC_DNS(8,8,8,8);

bool wmApplyIpConfig(const char* ssid){
  bool ok;
  if(ssid && strcmp(ssid,WM_STATIC_SSID)==0){
    ok=WiFi.config(WM_STATIC_IP, WM_STATIC_GW, WM_STATIC_MASK, WM_STATIC_DNS);
  }else{
    // All-zero = back to DHCP.
    ok=WiFi.config(IPAddress(0,0,0,0), IPAddress(0,0,0,0), IPAddress(0,0,0,0));
  }
  Serial.printf("IPCFG ssid=%s static=%d ok=%d\n", ssid?ssid:"?", (ssid&&strcmp(ssid,WM_STATIC_SSID)==0), ok);
  return ok;
}

// The ESP is also its own access point, always on: join "TeacherAlarm-Setup"
// from any phone/laptop and open http://192.168.4.1 for the same WiFi manager.
// No home network needed to reach the device.
const char* WM_AP_SSID = "TeacherAlarm-Setup";
const IPAddress WM_AP_IP(192,168,4,1);
const IPAddress WM_AP_MASK(255,255,255,0);
DNSServer wmDns;

void initNet(){
  WiFi.mode(WIFI_AP_STA);
  WiFi.setSleep(false);          // modem sleep adds 100-300ms to every request
  WiFi.setAutoReconnect(true);
  WiFi.persistent(false);
  WiFi.softAPConfig(WM_AP_IP, WM_AP_IP, WM_AP_MASK);
  WiFi.softAP(WM_AP_SSID);
  wmDns.start(53, "*", WM_AP_IP);  // captive-portal DNS: any domain opens the manager
  Serial.printf("WIFI-AP ready: %s at %s\n", WM_AP_SSID, WM_AP_IP.toString().c_str());
  wmApplyIpConfig(WIFI_SSID[0]);
  WiFi.begin(WIFI_SSID[0], WIFI_PASS[0]);
  netOK=false;
  Serial.println("WiFi connecting...");
}

void startNtp(){
  // Real wall clock. Never trust the server response for the time: Vercel runs
  // in UTC and "9:05:09" style strings were being parsed wrong on the ESP.
  configTime(TZ_OFFSET_SEC, 0, NTP_A, NTP_B, NTP_C);
}

bool syncClock(){
  struct tm t;
  if(!getLocalTime(&t, 300)) return false;
  if(t.tm_year < 120) return false;   // clock still at 1970
  timeOK=true;
  Serial.printf("NTP: %s %02d:%02d:%02d\n", D[t.tm_wday], t.tm_hour, t.tm_min, t.tm_sec);
  return true;
}

// --- Browser WiFi manager (local STA web server) ----------------------------
// Open http://<esp-ip>/ from a phone/laptop on the same network. It lists
// nearby networks, connects on tap, asks for a password only the first time a
// secured network is joined, keeps saved networks, and can forget/disconnect.
// The server only runs while the ESP itself is on WiFi (it needs an IP).
WebServer wmServer(80);
bool wmOn=false;
String wmPendingSsid=""; String wmPendingPass=""; unsigned long wmPendingUntil=0;
bool wmPendBegun=false; unsigned long wmPendSince=0;
unsigned long wifiHoldUntil=0;
String wmLastMsg=""; unsigned long wmLastUntil=0; bool wmLastOk=false;

void wmNote(bool ok,const String& m){
  wmLastOk=ok; wmLastMsg=m; wmLastUntil=millis()+30000;
  Serial.printf("WIFI-MGR %s: %s\n", ok?"ok":"fail", m.c_str());
}
void wmTakeWifi(){ if(dataMux) xSemaphoreTake(dataMux, portMAX_DELAY); }
void wmGiveWifi(){ if(dataMux) xSemaphoreGive(dataMux); }
void wmSetPending(const String& ssid,const String& pass,unsigned long ms){
  wmPendingSsid=ssid; wmPendingPass=pass; wmPendingUntil=millis()+ms;
}
void wmClearPending(){ wmPendingSsid=""; wmPendingPass=""; wmPendingUntil=0; }
bool wmPendingActive(){ return wmPendingSsid.length()>0 && millis()<wmPendingUntil; }

// One shared join path for the touchscreen and the browser: remember the
// requested network, drop the current link, and start joining it.
void wmBeginJoin(const char* ssid,const char* pass,const String& note){
  if(!ssid||!*ssid)return;
  wmSetPending(String(ssid), String(pass?pass:""), 25000);
  wmPendBegun=false;
  wifiHoldUntil=0;
  wmTakeWifi(); WiFi.disconnect(); wmApplyIpConfig(ssid); WiFi.begin(ssid, pass?pass:""); wmGiveWifi();
  wmNote(true, note);
}
void wmDoDisconnect(unsigned long holdMs){
  wmClearPending(); wifiHoldUntil=millis()+holdMs;
  wmTakeWifi(); WiFi.disconnect(); wmGiveWifi();
}

void wmAddSaved(JsonArray a){
  String s=wifiSaved; int p=0;
  while(p<=s.length()){
    int c=s.indexOf(',',p);
    String e=(c<0)?s.substring(p):s.substring(p,c);
    int sep=e.indexOf(':');
    if(sep>0) a.add(e.substring(0,sep));
    if(c<0)break; p=c+1;
  }
}

void wmStatusTo(JsonDocument& doc){
  bool up=(WiFi.status()==WL_CONNECTED);
  doc["connected"]=up;
  doc["ssid"]=up?WiFi.SSID():"";
  doc["ip"]=up?WiFi.localIP().toString():"";
  doc["rssi"]=up?WiFi.RSSI():0;
  doc["fixed"]=up && WiFi.SSID()==String(WM_STATIC_SSID);
  doc["apSsid"]=WM_AP_SSID;
  doc["apIp"]=WM_AP_IP.toString();
  doc["pending"]=wmPendingActive()?wmPendingSsid:"";
  if(wmLastMsg.length()>0 && millis()<wmLastUntil){
    doc["lastOk"]=wmLastOk; doc["lastMsg"]=wmLastMsg;
  }
  wmAddSaved(doc["saved"].to<JsonArray>());
}

void wmScanTo(JsonDocument& doc){
  wmTakeWifi();
  WiFi.scanDelete();
  int n=WiFi.scanNetworks();
  JsonArray a=doc["networks"].to<JsonArray>();
  int kept=0;
  for(int i=0;i<n && kept<24;i++){
    String ssid=WiFi.SSID(i);
    if(ssid.length()==0)continue;
    JsonObject o=a.add<JsonObject>();
    o["ssid"]=ssid;
    o["rssi"]=WiFi.RSSI(i);
    o["encrypted"]=WiFi.encryptionType(i)!=WIFI_AUTH_OPEN;
    kept++;
  }
  WiFi.scanDelete();
  wmGiveWifi();
  wmStatusTo(doc);
}

String wmPage(){
  return R"wmhtml(<!doctype html><html lang="en"><head>
<meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>Teacher Alarm - WiFi</title>
<style>
*{box-sizing:border-box}body{margin:0;background:#0a0e17;color:#f3f7ff;font-family:-apple-system,Segoe UI,Roboto,sans-serif}
.wrap{max-width:520px;margin:0 auto;padding:18px}
h1{font-size:20px;margin:0 0 2px}.sub{color:#94a3b8;font-size:13px;margin:0 0 14px}
.card{background:#0f1524;border:1px solid #25304a;border-radius:14px;padding:14px;margin-bottom:12px}
.cur{font-size:15px;margin:0 0 4px}.ip{color:#94a3b8;font-size:13px;margin:0 0 10px;word-break:break-all}
.row{display:flex;gap:10px}button{border:0;border-radius:10px;padding:12px;font-size:15px;font-weight:600;cursor:pointer}
.go{background:#f59e0b;color:#0a0e17;flex:1}.ghost{background:#141b30;color:#94a3b8;border:1px solid #25304a;flex:1}
.danger{background:#3a1420;color:#fb7185;border:1px solid #5b2233;flex:1}
.net{display:flex;align-items:center;gap:10px;padding:11px;border:1px solid #25304a;border-radius:12px;margin-bottom:8px;background:#101727}
.net.cur{border-color:#10b981;box-shadow:0 0 0 1px #10b981}
.name{flex:1;font-size:15px;word-break:break-all}.tag{font-size:11px;padding:2px 9px;border-radius:999px;font-weight:700}
.saved{background:#122024;color:#10b981}.lock{color:#94a3b8;font-size:12px}
.mini{background:#141b30;color:#f3f7ff;border:1px solid #25304a;border-radius:8px;padding:7px 10px;font-size:13px;font-weight:600}
.field{width:100%;background:#141b30;border:1px solid #25304a;color:#f3f7ff;border-radius:10px;padding:12px;font-size:15px;margin-bottom:10px;outline:none}
#msg{color:#94a3b8;font-size:13px;text-align:center;min-height:18px;margin-top:10px}
#msg.ok{color:#10b981}#msg.err{color:#fb7185}
.lbl{color:#94a3b8;font-size:12px;margin:0 0 6px}
</style></head><body><div class="wrap">
<h1>WiFi manager</h1><p class="sub">Reached via the device hotspot or its home IP. Password is asked only the first time a secured network is joined.</p>
<div class="card"><p class="cur" id="cur">Checking…</p><p class="ip" id="ip"></p>
<div class="row"><button class="ghost" id="scanBtn">Scan</button><button class="danger" id="discBtn">Disconnect</button></div></div>
<div class="card" id="savedCard" style="display:none"><p class="lbl">SAVED NETWORKS</p><div id="saved"></div></div>
<div class="card"><p class="lbl">AVAILABLE NETWORKS</p><div id="list"><p style="color:#94a3b8">Press Scan.</p></div></div>
<div class="card" id="conn" style="display:none"><p class="lbl">CONNECT</p>
<p style="margin:0 0 10px;font-size:15px;word-break:break-all"><b id="ssidName"></b></p>
<input class="field" id="pw" type="password" placeholder="Password" autocomplete="off">
<div class="row"><button class="ghost" id="backBtn">Back</button><button class="go" id="goBtn">Connect</button></div></div>
<div class="card"><p class="lbl">JOIN ANOTHER NETWORK</p>
<input class="field" id="mSsid" placeholder="Network name (SSID)" autocomplete="off">
<input class="field" id="mPw" type="password" placeholder="Password (blank for open networks)" autocomplete="off">
<div class="row"><button class="go" id="mGo">Join</button></div></div>
<div id="msg"></div></div>
<script>
var SCAN=[],SEL=-1;
function el(id){return document.getElementById(id);}
function msg(t,ok){var m=el('msg');m.textContent=t||'';m.className=ok===true?'ok':(ok===false?'err':'');}
async function status(){
  try{var r=await fetch('/api/status');var d=await r.json();
    el('cur').textContent=d.connected?('Connected: '+(d.ssid||'')):'Not connected';
    el('ip').textContent=d.connected?('Device IP: '+d.ip+' · '+d.rssi+' dBm'):(d.pending?('Joining: '+d.pending+'…'):'');
    if(d.lastMsg)msg(d.lastMsg,d.lastOk);
    var sv=el('saved'),card=el('savedCard');
    if(d.saved&&d.saved.length){card.style.display='block';
      sv.innerHTML='';
      d.saved.forEach(function(s){
        var row=document.createElement('div');row.className='net';
        var nm=document.createElement('span');nm.className='name';nm.textContent=s;row.appendChild(nm);
        if(d.connected&&d.ssid===s){var t=document.createElement('span');t.className='tag saved';t.textContent='current';row.appendChild(t);}
        var c=document.createElement('button');c.className='mini';c.textContent='Connect';c.onclick=function(){quickConnect(s);};row.appendChild(c);
        var f=document.createElement('button');f.className='mini';f.textContent='Forget';f.onclick=function(){forget(s);};row.appendChild(f);
        sv.appendChild(row);
      });
    }else{card.style.display='none';sv.innerHTML='';}
  }catch(e){el('cur').textContent='Device unreachable';}
}
async function scan(){
  msg('Scanning…');var list=el('list');list.innerHTML='<p style="color:#94a3b8">Scanning…</p>';
  try{var r=await fetch('/api/scan');var d=await r.json();SCAN=d.networks||[];
    list.innerHTML='';
    if(!SCAN.length){list.innerHTML='<p style="color:#94a3b8">No networks found. Move closer or scan again.</p>';}
    SCAN.forEach(function(n,i){
      var row=document.createElement('div');row.className='net'+((d.connected&&d.ssid===n.ssid)?' cur':'');
      var nm=document.createElement('span');nm.className='name';nm.textContent=n.ssid;row.appendChild(nm);
      if(n.encrypted){var l=document.createElement('span');l.className='lock';l.textContent='secured';row.appendChild(l);}
      if(d.saved&&d.saved.indexOf(n.ssid)>=0){var t=document.createElement('span');t.className='tag saved';t.textContent='saved';row.appendChild(t);}
      if(d.connected&&d.ssid===n.ssid){var c=document.createElement('span');c.className='tag saved';c.textContent='current';row.appendChild(c);}
      var b=document.createElement('button');b.className='mini';
      b.textContent=(d.connected&&d.ssid===n.ssid)?'Leave':'Connect';
      b.onclick=function(){
        if(d.connected&&d.ssid===n.ssid){disconnect();return;}
        pick(i);
      };
      row.appendChild(b);list.appendChild(row);
    });
    msg('');status();
  }catch(e){msg('Scan failed. Is the device still online? Jump back after it rejoins.',false);}
}
function pick(i){SEL=i;var n=SCAN[i];if(!n)return;
  el('ssidName').textContent=n.ssid;el('conn').style.display='block';
  var needPw=n.encrypted&&!(window._saved||[]).includes(n.ssid);
  el('pw').value='';el('pw').style.display=needPw?'block':'none';
  el('conn').scrollIntoView({behavior:'smooth',block:'center'});
}
function back(){el('conn').style.display='none';SEL=-1;}
async function post(url,body){
  var r=await fetch(url,{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify(body||{})});
  return r.json();
}
async function quickConnect(ssid){msg('Connecting to '+ssid+'…');try{var d=await post('/api/connect',{ssid:ssid});msg(d.message||(d.ok?'Connecting…':'Failed'),d.ok);status();}catch(e){msg('Request failed.',false);}}
async function connect(){
  if(SEL<0)return;var n=SCAN[SEL];var pw=el('pw').value||'';
  if(n.encrypted&&!pw){var st={};try{var r=await fetch('/api/status');st=await r.json();}catch(e){}
    if(!(st.saved||[]).includes(n.ssid)){msg('Enter the network password (first time only).',false);return;}}
  msg('Connecting to '+n.ssid+'…');
  try{var d=await post('/api/connect',{ssid:n.ssid,password:pw,encrypted:!!n.encrypted});
    msg(d.message||(d.ok?'Connecting…':'Failed'),d.ok);back();status();
  }catch(e){msg('Request failed. The device may be switching networks; wait and reload.',false);}
}
async function joinManual(){
  var s=el('mSsid').value.trim(),p=el('mPw').value||'';
  if(!s){msg('Type the network name first.',false);return;}
  msg('Connecting to '+s+'…');
  try{var d=await post('/api/connect',{ssid:s,password:p});msg(d.message||(d.ok?'Connecting…':'Failed'),d.ok);status();}
  catch(e){msg('Request failed. The device may be switching networks; wait and reload.',false);}
}
async function disconnect(){msg('Disconnecting…');try{await post('/api/disconnect',{});msg('Disconnected. Reconnect from the device screen or wait for auto-rejoin.',true);}catch(e){msg('Disconnect sent. The page will go offline now.',true);}}
async function forget(s){try{var d=await post('/api/forget',{ssid:s});msg(d.message||'Saved entry removed.',d.ok);scan();}catch(e){msg('Forget failed.',false);}}
el('scanBtn').onclick=scan;el('discBtn').onclick=disconnect;
el('backBtn').onclick=back;el('goBtn').onclick=connect;el('mGo').onclick=joinManual;
window._saved=[];
setInterval(async function(){try{var r=await fetch('/api/status');var d=await r.json();window._saved=d.saved||[];}catch(e){}},4000);
status();
</script></body></html>
)wmhtml";
}

void wmHandleRoot(){
  // A hijacked OS probe domain (e.g. msftconnecttest.com) landing on "/" via
  // the setup AP: bounce to the raw IP so the address bar, cookies and the
  // same-origin /api/* calls are all consistent. STA-side requests are served
  // as-is regardless of host.
  if(wmServer.client().localIP()==WM_AP_IP){
    String h=wmServer.hostHeader(); h.toLowerCase();
    int ci=h.indexOf(':'); if(ci>0)h=h.substring(0,ci);
    h.trim();
    if(h.length()>0 && h!="192.168.4.1"){
      wmServer.sendHeader("Location","http://192.168.4.1/");
      wmServer.send(302,"text/plain","");
      return;
    }
  }
  wmServer.send(200,"text/html",wmPage());
}
// OS captive-portal probes (Windows/Android/iOS/Kindle): answer 200 with the
// manager page itself, so the portal mini-browser renders our UI instead of
// chasing the probe domain.
void wmHandlePortalProbe(){ wmServer.send(200,"text/html",wmPage()); }
void wmHandleStatus(){
  JsonDocument doc; wmStatusTo(doc);
  String out; serializeJson(doc,out);
  wmServer.send(200,"application/json",out);
}
void wmHandleScan(){
  JsonDocument doc; wmScanTo(doc);
  String out; serializeJson(doc,out);
  wmServer.send(200,"application/json",out);
}
void wmSendErr(int code,const char* err){
  JsonDocument doc; doc["ok"]=false; doc["error"]=err;
  String out; serializeJson(doc,out);
  wmServer.send(code,"application/json",out);
}
void wmHandleConnect(){
  if(wmServer.method()!=HTTP_POST){ wmSendErr(405,"POST only"); return; }
  JsonDocument doc;
  if(deserializeJson(doc,wmServer.arg("plain")) || !doc["ssid"].is<String>()){
    wmSendErr(400,"bad request"); return;
  }
  String ssid=doc["ssid"].as<String>(); ssid.trim();
  String pass=doc["password"]|"";
  bool encrypted=doc["encrypted"]|true;
  if(ssid.length()==0 || ssid.length()>32){ wmSendErr(400,"empty ssid"); return; }
  if(pass.length()>64){ wmSendErr(400,"password too long"); return; }
  bool hasSaved=wifiHasSaved(ssid.c_str());
  String usePass=pass;
  if(usePass.length()==0){
    if(hasSaved){ usePass=wifiPassFor(ssid.c_str()); }
    else if(encrypted){ wmSendErr(400,"password required the first time"); return; }
    // else: open network, blank password is valid
  }
  // First-time secured joins are stored; saved joins reuse the stored key
  // unless the user typed a replacement.
  wifiSaveNetwork(ssid.c_str(), usePass.c_str());
  wmBeginJoin(ssid.c_str(), usePass.c_str(), "Connecting to "+ssid+"...");
  JsonDocument res; res["ok"]=true; res["saved"]=true;
  res["message"]=String("Connecting to ")+ssid+"...";
  String out; serializeJson(res,out);
  wmServer.send(200,"application/json",out);
}
void wmHandleDisconnect(){
  JsonDocument res; res["ok"]=true;
  res["message"]="Disconnected. The device pauses auto-rejoin briefly.";
  String out; serializeJson(res,out);
  wmServer.send(200,"application/json",out);
  wmNote(true,"Disconnected by browser request");
  wmDoDisconnect(45000);
}
void wmHandleForget(){
  if(wmServer.method()!=HTTP_POST){ wmSendErr(405,"POST only"); return; }
  JsonDocument doc;
  if(deserializeJson(doc,wmServer.arg("plain")) || !doc["ssid"].is<String>()){
    wmSendErr(400,"bad request"); return;
  }
  String ssid=doc["ssid"].as<String>(); ssid.trim();
  if(ssid.length()==0){ wmSendErr(400,"empty ssid"); return; }
  wifiForgetNetwork(ssid.c_str());
  if(wmPendingSsid==ssid) wmClearPending();
  wmNote(true,"Forgot "+ssid);
  JsonDocument res; res["ok"]=true; res["message"]=String("Forgot ")+ssid;
  String out; serializeJson(res,out);
  wmServer.send(200,"application/json",out);
}
void wmInitRoutes(){
  wmServer.on("/",HTTP_GET,wmHandleRoot);
  wmServer.on("/api/status",HTTP_GET,wmHandleStatus);
  wmServer.on("/api/scan",HTTP_GET,wmHandleScan);
  wmServer.on("/api/connect",HTTP_POST,wmHandleConnect);
  wmServer.on("/api/disconnect",HTTP_POST,wmHandleDisconnect);
  wmServer.on("/api/forget",HTTP_POST,wmHandleForget);
  // Captive-portal detection endpoints of the major OSes.
  wmServer.on("/generate_204",HTTP_GET,wmHandlePortalProbe);       // Android
  wmServer.on("/redirect",HTTP_GET,wmHandlePortalProbe);           // Windows
  wmServer.on("/ncsi.txt",HTTP_GET,wmHandlePortalProbe);           // Windows
  wmServer.on("/connecttest.txt",HTTP_GET,wmHandlePortalProbe);    // Windows
  wmServer.on("/hotspot-detect.html",HTTP_GET,wmHandlePortalProbe);// iOS/macOS
  wmServer.on("/library/test/success.html",HTTP_GET,wmHandlePortalProbe);
  wmServer.on("/success.txt",HTTP_GET,wmHandlePortalProbe);
  wmServer.on("/kindle-wifi/wifistub.html",HTTP_GET,wmHandlePortalProbe);
  wmServer.onNotFound([](){
    // Absolute redirect: a relative "/" would keep the hijacked probe domain
    // in the address bar (the msftconnecttest.com issue). STA-side unknowns 404.
    if(wmServer.client().localIP()==WM_AP_IP){
      wmServer.sendHeader("Location","http://192.168.4.1/");
      wmServer.send(302,"text/plain","");
    }else{
      wmServer.send(404,"text/plain","not found");
    }
  });
}
// Runs inside the network task. The setup AP is always up, so the portal is
// always served (on 192.168.4.1 via the AP, and on the STA IP when joined).
void wmPollServer(){
  if(!wmOn){ wmServer.begin(); wmOn=true; Serial.println("WIFI-MGR ready"); }
  wmServer.handleClient();
  wmDns.processNextRequest();
}

void wsEvent(WStype_t type, uint8_t *payload, size_t length);

unsigned long wsRef=0;
String nextRef(){ return String(++wsRef); }

void wsSubscribe(){
  // Supabase Realtime (Phoenix) join. Two things the old version was missing:
  //  1. access_token must be sent, otherwise the channel is dropped silently.
  //  2. we must wait for the server's "ok" before treating it as subscribed.
  String join = String("{\"topic\":\"realtime:public:slots\",\"event\":\"phx_join\",\"payload\":{\"config\":{")
    + "\"broadcast\":{\"self\":false},"
    + "\"presence\":{\"key\":\"\"},"
    + "\"private\":false,"
    + "\"postgres_changes\":[{\"event\":\"*\",\"schema\":\"public\",\"table\":\"slots\"}]"
    + "},\"access_token\":\"" + String(SUPABASE_KEY) + "\"},\"ref\":\"" + nextRef() + "\"}";
  ws.sendTXT(join);
  Serial.println("RT: join sent");
}

void wsHeartbeat(){
  // Phoenix heartbeat MESSAGE. Raw websocket ping frames (enableHeartbeat) are
  // not enough - Supabase closes the socket after ~60s without this.
  ws.sendTXT(String("{\"topic\":\"phoenix\",\"event\":\"heartbeat\",\"payload\":{},\"ref\":\"")+nextRef()+"\"}");
}

void wsConnect(){
  ws.onEvent(wsEvent);                 // register BEFORE connecting
  ws.setReconnectInterval(5000);
  ws.beginSSL(SUPABASE_WS_HOST, 443, SUPABASE_WS_PATH);
}

void wsEvent(WStype_t type, uint8_t *payload, size_t length){
  switch(type){
    case WStype_CONNECTED:
      Serial.println("RT: socket open");
      rtUp=false;                      // open != subscribed
      rtHbMs=millis();
      wsSubscribe();
      break;
    case WStype_TEXT:{
      String msg((char*)payload, length);
      if(msg.indexOf("\"event\":\"system\"")>=0){
        // THE OLD BUG: this branch also fires on SUCCESS. The old code treated
        // every system message as a failure, cleared rtUp, stopped sending
        // heartbeats and the socket died ~60s later.
        if(msg.indexOf("\"status\":\"ok\"")>=0){
          rtUp=true;
          needRefresh=true;            // pull a fresh snapshot on (re)subscribe
          Serial.println("RT: subscribed to postgres changes");
        }else{
          rtUp=false;
          needRefresh=true;
          Serial.printf("RT: subscribe failed -> polling. %s\n", msg.c_str());
        }
        break;
      }
      if(msg.indexOf("\"event\":\"phx_error\"")>=0 || msg.indexOf("Unable to subscribe")>=0){
        rtUp=false; needRefresh=true;
        Serial.printf("RT: error %s\n", msg.c_str());
        break;
      }
      if(msg.indexOf("postgres_changes")>=0 && msg.indexOf("\"record\"")>=0){
        Serial.println("RT: slots changed");
        needRefresh=true;
      }
      break;
    }
    case WStype_DISCONNECTED:
      if(rtUp) Serial.println("RT: disconnected");
      rtUp=false;
      break;
    default:
      break;
  }
}

void drW();
void drD();
void drK();
void drWifi();
void oWifi(uint16_t x,uint16_t y);
void doWifiScan();
void wifiConnectSelected(const char* ssid, const char* pass);

void fetchSchedule(){
  if(WiFi.status()!=WL_CONNECTED){netOK=false;return;}
  netOK=true;
  // Ask for the day we are ACTUALLY on. Until NTP has given us a real clock,
  // don't send a day at all - the server computes today in Asia/Kolkata and we
  // take its word for it. This stops the boot flash of "defaults to Monday".
  String url=String(API_HOST)+"/api/status?structure="+String(cat?"primary":"secondary");
  if(timeOK) url+="&day="+String(D[(cDay>=0&&cDay<7)?cDay:1]);
  if(teacherId.length()) url+="&tid="+teacherId;
  url+="&t="+String(millis());            // cache buster
  if(!g_httpReady){ g_sec.setInsecure(); g_sec.setTimeout(8); g_httpReady=true; }
  g_http.setReuse(true);              // keep the TLS session alive between polls
  if(!g_http.begin(g_sec,url)){ cloudOK=false; Serial.println("FETCH begin() failed"); return; }
  g_http.setConnectTimeout(8000);
  g_http.setTimeout(8000);
  g_http.addHeader("Cache-Control","no-cache");
  g_http.addHeader("Pragma","no-cache");
  g_http.addHeader("Accept","application/json");
  int code=g_http.GET();
  if(code!=200){
    g_http.end();
    cloudOK=false;
    fetchFails++;
    // Negative codes are client-side. -1 with a low heap number is the
    // out-of-memory signature; send this line if it still misbehaves.
    Serial.printf("FETCH failed code=%d (%s) fails=%d freeHeap=%u largestBlock=%u\n",
      code, HTTPClient::errorToString(code).c_str(), fetchFails,
      (unsigned)ESP.getFreeHeap(),
      (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
    if(fetchFails==3){
      // Drop and rebuild the TLS session; a half-dead socket never recovers
      // on its own and this is exactly the state that survived until reboot.
      Serial.println("FETCH: resetting TLS client");
      g_http.end(); g_sec.stop(); g_httpReady=false;
    }
    if(fetchFails>=6 && ws.isConnected()){
      Serial.println("FETCH: dropping websocket to free heap");
      ws.disconnect(); rtUp=false;
    }
    return;
  }
  fetchFails=0;
  String body=g_http.getString();g_http.end();
  JsonDocument doc;
  DeserializationError err=deserializeJson(doc,body);
  if(err){cloudOK=false;Serial.printf("FETCH parse error %s\n",err.c_str());return;}
  cloudOK=true;

  const char* day=doc["day"]|"";
  int dIdx=-1;for(int i=0;i<7;i++){if(strcmp(day,D[i])==0)dIdx=i;}
  // The clock comes from NTP now; the server day is only a cross-check.
  cloudDay=dIdx;

  // Fallback clock sync from HTTPS /api/status epoch when UDP NTP is blocked
  // (common on mobile hotspots / hotel / campus WiFi).
  unsigned long long ep=doc["epoch"]|0ULL;
  if(!timeOK && ep>1700000000ULL){
    struct timeval tv; tv.tv_sec=(time_t)ep; tv.tv_usec=0;
    settimeofday(&tv, nullptr);
    setenv("TZ", "IST-5:30", 1);
    tzset();
    timeOK=true;
    Serial.printf("CLOCK synced from HTTPS epoch=%llu\n", ep);
  }
  const char* pSt=doc["profileStructure"]|"";
  if(strcmp(pSt,"primary")==0) cloudCat=1;
  else if(strcmp(pSt,"secondary")==0) cloudCat=0;

  if(dataMux) xSemaphoreTake(dataMux, portMAX_DELAY);
  for(int i=0;i<PC;i++)cloudSubs[i]="";
  for(int i=0;i<PC;i++)cloudPresent[i]=false;
  JsonArray arr=doc["periods"].as<JsonArray>();
  int ai=0;
  for(JsonObject p:arr){
    if(ai>=PC)break;
    const char* subj=p["subject"]|"";
    if(subj&&strlen(subj)>0)cloudSubs[ai]=subj;
    ai++;
  }
  JsonArray att=doc["attendance"].as<JsonArray>();
  for(JsonVariant v:att){
    const char* t=v|"";
    if(!t)continue;
    for(int i=0;i<PC;i++){
      if(strcmp(t,TIMES[i])==0){cloudPresent[i]=true;break;}
    }
  }
  if(dataMux) xSemaphoreGive(dataMux);

  applyPending=true;   // UI thread copies it into subs[] and redraws
  Serial.printf("CLOUD day=%s all12=%s|%s|%s|%s|%s|%s|%s|%s|%s|%s|%s|%s\n",day,
    cloudSubs[0].c_str(),cloudSubs[1].c_str(),cloudSubs[2].c_str(),cloudSubs[3].c_str(),
    cloudSubs[4].c_str(),cloudSubs[5].c_str(),cloudSubs[6].c_str(),cloudSubs[7].c_str(),
    cloudSubs[8].c_str(),cloudSubs[9].c_str(),cloudSubs[10].c_str(),cloudSubs[11].c_str());
}

// --- blocking workers, only ever called from the network task ---------------
static int postJsonReuse(const String &url, const String &body, String &respOut){
  if(!g_httpReady){ g_sec.setInsecure(); g_sec.setTimeout(8); g_httpReady=true; }
  g_http.end();
  g_http.setReuse(true);
  if(!g_http.begin(g_sec, url)) return -100;
  g_http.setConnectTimeout(8000);
  g_http.setTimeout(8000);
  g_http.addHeader("Content-Type","application/json");
  int code=g_http.POST(body);
  respOut=(code>0)?g_http.getString():String("");
  g_http.end();
  if(code<0){ g_sec.stop(); g_httpReady=false; }
  return code;
}

static int activeDayIdx(){
  if(timeOK && cDay>=0 && cDay<7) return cDay;
  if(cloudDay>=0 && cloudDay<7) return cloudDay;
  return (cDay>=0 && cDay<7) ? cDay : 1;
}

static String jsonEscape(const String &s){
  String o; o.reserve(s.length());
  for(size_t i=0;i<s.length();i++){
    char c=s[i];
    if(c=='"' || c=='\\') o+='\\';
    o+=c;
  }
  return o;
}

bool doUploadSlot(int idx, const String &subject){
  if(idx<0||idx>=PC)return true;
  if(WiFi.status()!=WL_CONNECTED)return false;
  const char* dn=D[activeDayIdx()];
  String body="{\"changes\":[{\"day\":\""+String(dn)+"\",\"periodTime\":\""+String(TIMES[idx])+"\",\"subject\":\""+jsonEscape(subject)+"\"}]}";
  String resp;
  int code=postJsonReuse(String(API_HOST)+"/api/slots", body, resp);
  Serial.printf("UPLOAD %s %s -> %s code=%d %s\n",dn,TIMES[idx],subject.c_str(),code,resp.c_str());
  return (code>=200 && code<300);
}

void doUploadStructure(){
  if(WiFi.status()!=WL_CONNECTED)return;
  String body="{\"structure\":\""+String(cat?"primary":"secondary")+"\"}";
  String resp;
  int code=postJsonReuse(String(API_HOST)+"/api/profile", body, resp);
  Serial.printf("UPLOAD structure=%s code=%d\n",cat?"primary":"secondary",code);
}

// Mark the given period as attended. Called from the net task only (blocking).
bool doUploadPresent(int idx){
  if(idx<0||idx>=PC)return true;
  if(WiFi.status()!=WL_CONNECTED)return false;
  const char* dn=D[activeDayIdx()];
  String uid=teacherId.length()?teacherId:String("esp32");
  String body="{\"uid\":\""+jsonEscape(uid)+"\",\"day\":\""+String(dn)+"\",\"periodTime\":\""+String(TIMES[idx])+"\"}";
  String resp;
  int code=postJsonReuse(String(API_HOST)+"/api/attendance", body, resp);
  Serial.printf("PRESENT %s %s uid=%s code=%d %s\n",dn,TIMES[idx],uid.c_str(),code,resp.c_str());
  return (code>=200 && code<300);
}


// --- non-blocking API used by the touch handlers ----------------------------
String upSubject[12];
void uploadSlot(int idx){
  if(idx<0||idx>=PC)return;
  dirtySlotsMask|=(1U<<idx);
  if(!upQ)return;
  upSubject[idx]=subs[idx];
  UpJob j={idx,false};
  xQueueSend(upQ,&j,0);
}
void uploadStructure(){
  if(!upQ)return;
  UpJob j={-1,true};
  xQueueSend(upQ,&j,0);
}

// Non-blocking: enqueue a "mark present" for the current period. The net task
// does the HTTPS POST; the UI marks it locally so the alarm clears instantly.
void markPresent(){
  int idx=cPer();
  if(idx<0||strcmp(TYPES[idx],"break")==0||strcmp(TYPES[idx],"lunch")==0)return;
  dirtyPresentMask|=(1U<<idx);
  present[idx]=true;               // instantly stop the alarm for this period
  if(!presentQ)return;
  int j=idx;
  xQueueSend(presentQ,&j,0);
}

void tick2(){
  struct tm t;
  if(timeOK && getLocalTime(&t, 0)){
    cDay=t.tm_wday; cH=t.tm_hour; cM=t.tm_min; cS=t.tm_sec;
    return;
  }
  // Fallback fake clock only until NTP lands. The server tells us the real
  // day before NTP does, so use cloudDay for the label instead of a boot-time
  // Monday default.
  unsigned long e=(millis()-bootMs)/1000;int tm=8*60+e/60;int d=tm/(24*60);
  tm%=24*60;cH=tm/60;cM=tm%60;
  if(cloudDay>=0&&cloudDay<7)cDay=cloudDay;else cDay=(1+d)%7;
}

// Everything that can block lives here, on core 0, so the UI never freezes.
void netTask(void*){
  unsigned long lastWifiTry=0,lastPoll=0,lastNtp=0,rtJoinMs=0,lastRetry=0;
  static uint8_t wifiIdx=0;
  static unsigned long phaseSince=0;
  static bool hardPhase=false;
  static bool phaseInit=false;
  static unsigned long candSince=0;
  static unsigned long candDwell=8000;
  static bool candBegun=false;
  bool wsStarted=false;
  for(;;){
    wmPollServer();
    if(WiFi.status()!=WL_CONNECTED){
      netOK=false; rtUp=false;
      // While the user is scanning/joining a network on the touchscreen, back
      // off so we don't yank the adapter out from under the scan or the click.
      if(wifiBusy){ vTaskDelay(pdMS_TO_TICKS(200)); continue; }
      // Explicit disconnects pause auto-rejoin briefly so the user can pick
      // another network first.
      if(millis()<wifiHoldUntil){ vTaskDelay(pdMS_TO_TICKS(250)); continue; }
      if(millis()-lastWifiTry>2000){
        lastWifiTry=millis();
        // A manually requested network (touchscreen or browser) is retried
        // exclusively until it joins or its window expires. Re-begin at most
        // every 10s so a slow handshake is never yanked mid-flight.
        if(wmPendingActive()){
          if(!wmPendBegun || millis()-wmPendSince>10000){
            wmTakeWifi(); WiFi.disconnect();
            wmApplyIpConfig(wmPendingSsid.c_str());
            WiFi.begin(wmPendingSsid.c_str(), wmPendingPass.c_str()); wmGiveWifi();
            wmPendSince=millis(); wmPendBegun=true;
          }
        }else{
          if(wmPendingSsid.length()>0){ wmClearPending(); wmPendBegun=false; }
          // Saved networks (e.g. out-of-station hotspot/WiFi) are tried FIRST
          // so the device connects in ~3s instead of waiting 60s on home SSIDs.
          // Every 30s we alternate between saved networks and hardcoded fallback.
          int scnt=wifiSavedCount();
          if(!phaseInit){ phaseInit=true; hardPhase=(scnt==0); phaseSince=millis(); }
          if(millis()-phaseSince>30000){
            hardPhase = (scnt==0) ? true : !hardPhase;
            phaseSince=millis(); wifiIdx=0; candBegun=false;
          }
          if(!candBegun || millis()-candSince>candDwell){
            if(candBegun){
              if(hardPhase) wifiIdx=(wifiIdx+1)%WIFI_NETS;
              else if(scnt>0) wifiIdx=(wifiIdx+1)%scnt;
              else wifiIdx=(wifiIdx+1)%WIFI_NETS;
            }
            String ss,ps,ssH,psH;
            const char *trySsid, *tryPass;
            if(hardPhase){
              uint8_t i=wifiIdx%WIFI_NETS;
              trySsid=WIFI_SSID[i]; tryPass=WIFI_PASS[i];
              candDwell=(i==0)?12000:8000;
            }else if(scnt>0 && wifiSavedEntry(wifiIdx,ss,ps)){
              ssH=ss; psH=ps; trySsid=ssH.c_str(); tryPass=psH.c_str();
              candDwell=10000;
            }else{
              uint8_t i=wifiIdx%WIFI_NETS;
              trySsid=WIFI_SSID[i]; tryPass=WIFI_PASS[i];
              candDwell=8000;
            }
            wmTakeWifi(); WiFi.disconnect(); wmApplyIpConfig(trySsid);
            WiFi.begin(trySsid,tryPass); wmGiveWifi();
            candSince=millis(); candBegun=true;
          }
        }
      }
      vTaskDelay(pdMS_TO_TICKS(250));
      continue;
    }

    if(!netOK){
      netOK=true;
      Serial.printf("WiFi: %s  rssi=%d\n",WiFi.localIP().toString().c_str(),WiFi.RSSI());
      startNtp();
      needRefresh=true;
    }
    // Back online — next drop starts over with saved networks first (if any).
    phaseInit=false; phaseSince=0; wifiIdx=0;
    candBegun=false;
    wmClearPending(); wmPendBegun=false; wifiHoldUntil=0;
    if(!timeOK && millis()-lastNtp>2000){ lastNtp=millis(); syncClock(); }

#if USE_REALTIME
    if(!wsStarted){ wsConnect(); wsStarted=true; }
    ws.loop();

    if(ws.isConnected() && millis()-rtHbMs>25000){ rtHbMs=millis(); wsHeartbeat(); }
#else
    (void)wsStarted; (void)rtJoinMs;
#endif

    // Every 60s, re-join the realtime channel. Supabase silently drops
    // channels that sit idle; a fresh phx_join brings it back so push keeps
    // working instead of degrading to poll-only.
#if USE_REALTIME
    if(ws.isConnected() && millis()-rtJoinMs>60000){ rtJoinMs=millis(); wsSubscribe(); }
#endif

    UpJob j;
    while(xQueueReceive(upQ,&j,0)==pdTRUE){
      if(j.structure) doUploadStructure();
      else if(j.idx>=0 && j.idx<PC){
        if(doUploadSlot(j.idx, upSubject[j.idx])){
          dirtySlotsMask &= ~(1U<<j.idx);
          needRefresh=true;
        }
      }
    }

    int pj;
    while(xQueueReceive(presentQ,&pj,0)==pdTRUE){
      if(pj>=0 && pj<PC){
        if(doUploadPresent(pj)){
          dirtyPresentMask &= ~(1U<<pj);
          needRefresh=true;
        }
      }
    }

    // Retry any failed/offline edits every 5s until the server confirms 200 OK.
    if((dirtySlotsMask || dirtyPresentMask) && millis()-lastRetry>5000){
      lastRetry=millis();
      for(int i=0;i<PC;i++){
        if(dirtySlotsMask & (1U<<i)){
          String val;
          if(dataMux) xSemaphoreTake(dataMux, portMAX_DELAY);
          val = upSubject[i].length() ? upSubject[i] : subs[i];
          if(dataMux) xSemaphoreGive(dataMux);
          if(doUploadSlot(i, val)){
            dirtySlotsMask &= ~(1U<<i);
            needRefresh=true;
          }
        }
        if(dirtyPresentMask & (1U<<i)){
          if(doUploadPresent(i)){
            dirtyPresentMask &= ~(1U<<i);
            needRefresh=true;
          }
        }
      }
    }

    // Realtime is the fast path, but polling is ALWAYS a safety net. When
    // rtUp is true the socket can still go silently stale (channel dropped
    // with no DISCONNECTED event), which previously left the ESP blind to
    // website edits for up to 5 minutes. Polling every 15s guarantees the
    // ESP converges on server truth quickly no matter what.
    unsigned long gap = POLL_MS;
    if(needRefresh || millis()-lastPoll>gap){
      needRefresh=false;
      lastPoll=millis();
      Serial.println("NETTASK: fetching schedule (needRefresh or poll)");
      fetchSchedule();
    }

    vTaskDelay(pdMS_TO_TICKS(20));
  }
}
bool rawTouchDown() {
  return touch.tirqTouched() && touch.touched();
}

bool readStableRaw(TS_Point &out) {
  const int wanted = 5;
  int32_t xs[wanted], ys[wanted];
  int count = 0;
  uint32_t started = millis();

  while (count < wanted && millis() - started < 250) {
    if (rawTouchDown()) {
      TS_Point p = touch.getPoint();
      if (p.z > 40) {
        xs[count] = p.x;
        ys[count] = p.y;
        count++;
      }
    }
    delay(4);
  }
  if (count < 2) return false;

  for (int i = 1; i < count; i++) {
    int32_t vx = xs[i], vy = ys[i], j = i - 1;
    while (j >= 0 && xs[j] > vx) { xs[j + 1] = xs[j]; j--; }
    xs[j + 1] = vx;
    j = i - 1;
    while (j >= 0 && ys[j] > vy) { ys[j + 1] = ys[j]; j--; }
    ys[j + 1] = vy;
  }
  out.x = xs[count / 2];
  out.y = ys[count / 2];
  return true;
}

bool readTap(uint16_t *x, uint16_t *y) {
  bool down = rawTouchDown();
  if (!down) {
    touchWasDown = false;
    return false;
  }
  if (touchWasDown) return false;

  TS_Point p;
  if (!readStableRaw(p)) return false;
  touchWasDown = true;

  float screenX = calA * p.x + calB * p.y + calC;
  float screenY = calD * p.x + calE * p.y + calF;
  int ix = lroundf(screenX);
  int iy = lroundf(screenY);
  if (ix < -60 || ix > 379 || iy < -60 || iy > 299) return false;
  *x = constrain(ix, 0, 319);
  *y = constrain(iy, 0, 239);
  return true;
}

bool solve3x3(float a[3][4], float out[3]) {
  for (int col = 0; col < 3; col++) {
    int pivot = col;
    for (int row = col + 1; row < 3; row++)
      if (fabsf(a[row][col]) > fabsf(a[pivot][col])) pivot = row;
    if (fabsf(a[pivot][col]) < 0.000001f) return false;
    if (pivot != col)
      for (int k = col; k < 4; k++) { float v = a[col][k]; a[col][k] = a[pivot][k]; a[pivot][k] = v; }
    float div = a[col][col];
    for (int k = col; k < 4; k++) a[col][k] /= div;
    for (int row = 0; row < 3; row++) {
      if (row == col) continue;
      float factor = a[row][col];
      for (int k = col; k < 4; k++) a[row][k] -= factor * a[col][k];
    }
  }
  for (int i = 0; i < 3; i++) out[i] = a[i][3];
  return true;
}

bool fitAxis(const int32_t rawX[], const int32_t rawY[], const int16_t target[], int n, float out[3]) {
  float sxx = 0, sxy = 0, sx = 0, syy = 0, sy = 0;
  float sxt = 0, syt = 0, st = 0;
  for (int i = 0; i < n; i++) {
    float x = rawX[i], y = rawY[i], t = target[i];
    sxx += x*x; sxy += x*y; sx += x;
    syy += y*y; sy += y; sxt += x*t; syt += y*t; st += t;
  }
  float m[3][4] = {
    {sxx, sxy, sx, sxt},
    {sxy, syy, sy, syt},
    {sx,  sy,  (float)n, st}
  };
  return solve3x3(m, out);
}

void waitForRelease() {
  uint32_t started = millis();
  while (rawTouchDown() && millis() - started < 5000) delay(10);
  delay(100);
  touchWasDown = false;
}

bool calibrateTouch() {
  const int n = 5;
  const int16_t targetX[n] = {30, 289, 289, 30, 160};
  const int16_t targetY[n] = {30, 30, 209, 209, 120};
  int32_t rawX[n], rawY[n];

  for (int i = 0; i < n; i++) {
    tft.fillScreen(C_BG);
    tft.setTextDatum(TC_DATUM);
    tft.setTextColor(C_WHITE, C_BG);
    tft.setTextSize(1);
    tft.drawString("Touch and hold the cross", 160, 5, 1);
    tft.drawLine(targetX[i] - 10, targetY[i], targetX[i] + 10, targetY[i], C_RED);
    tft.drawLine(targetX[i], targetY[i] - 10, targetX[i], targetY[i] + 10, C_RED);
    tft.drawCircle(targetX[i], targetY[i], 4, C_WHITE);

    uint32_t timeout = millis() + 20000;
    while (!rawTouchDown() && (int32_t)(timeout - millis()) > 0) delay(10);
    if (!rawTouchDown()) return false;
    TS_Point p;
    if (!readStableRaw(p)) { i--; waitForRelease(); continue; }
    rawX[i] = p.x; rawY[i] = p.y;
    Serial.printf("cal %d: screen(%d,%d) raw(%ld,%ld)\n", i, targetX[i], targetY[i], (long)rawX[i], (long)rawY[i]);
    waitForRelease();
  }

  float xFit[3], yFit[3];
  if (!fitAxis(rawX, rawY, targetX, n, xFit) || !fitAxis(rawX, rawY, targetY, n, yFit)) return false;
  calA = xFit[0]; calB = xFit[1]; calC = xFit[2];
  calD = yFit[0]; calE = yFit[1]; calF = yFit[2];

  touchPrefs.begin("touchcal", false);
  touchPrefs.putFloat("a", calA); touchPrefs.putFloat("b", calB); touchPrefs.putFloat("c", calC);
  touchPrefs.putFloat("d", calD); touchPrefs.putFloat("e", calE); touchPrefs.putFloat("f", calF);
  touchPrefs.putBool("valid", true);
  touchPrefs.end();
  Serial.printf("saved calibration: %.7f %.7f %.3f / %.7f %.7f %.3f\n", calA, calB, calC, calD, calE, calF);
  return true;
}

bool loadCalibration() {
  touchPrefs.begin("touchcal", true);
  bool valid = touchPrefs.getBool("valid", false);
  if (valid) {
    calA = touchPrefs.getFloat("a", calA); calB = touchPrefs.getFloat("b", calB); calC = touchPrefs.getFloat("c", calC);
    calD = touchPrefs.getFloat("d", calD); calE = touchPrefs.getFloat("e", calE); calF = touchPrefs.getFloat("f", calF);
  }
  touchPrefs.end();
  return valid;
}

void drW(){
  tft.fillScreen(C_BG);
  tft.setTextColor(C_WHITE,C_BG);tft.setTextSize(2);tft.setTextDatum(TC_DATUM);
  tft.drawString("Teacher",160,30,1);tft.setTextSize(3);
  tft.drawString("Dashboard",160,56,1);
  tft.setTextSize(1);tft.setTextColor(C_DIM,C_BG);
  if(netOK){snprintf(buf,32,"WiFi: %s",WiFi.localIP().toString().c_str());tft.drawString(buf,160,120,1);}
  else tft.drawString("Connecting to WiFi...",160,120,1);
  rB(80,150,160,50,10,C_ACCENT);dB(80,150,160,50,10,C_ACCENT);
  tft.setTextColor(C_WHITE,C_ACCENT);tft.setTextSize(3);
  tft.drawString("START",160,162,1);tft.setTextDatum(TL_DATUM);
}

void drTop(){
  tick2();
  tft.fillRect(0,0,320,30,C_SURF);
  tft.setTextColor(C_WHITE,C_SURF);tft.setTextSize(2);tft.setTextDatum(TC_DATUM);
  snprintf(buf,32,"Today %s",D[cDay]);tft.drawString(buf,80,6,1);
  snprintf(buf,9,"%02d:%02d",cH,cM);tft.setTextColor(C_ACCENT,C_SURF);
  tft.setTextDatum(TR_DATUM);tft.drawString(buf,316,6,1);tft.setTextDatum(TL_DATUM);
  rB(TEST_RECT.x,TEST_RECT.y,TEST_RECT.w,TEST_RECT.h,6,C_RED);tft.setTextColor(C_WHITE,C_RED);tft.setTextSize(1);tft.setTextDatum(CC_DATUM);tft.drawString("Test",TEST_RECT.x+TEST_RECT.w/2,TEST_RECT.y+TEST_RECT.h/2,1);tft.setTextDatum(TL_DATUM);
}

void drD(){
  tick2();tft.fillScreen(C_BG);int p=cPer();bool a=p>=0&&cH<17&&cDay!=6;
  tft.fillRect(0,0,320,30,C_SURF);
  tft.setTextColor(C_WHITE,C_SURF);tft.setTextSize(2);tft.setTextDatum(TC_DATUM);
  snprintf(buf,32,"Today %s",D[cDay]);tft.drawString(buf,80,6,1);
  snprintf(buf,9,"%02d:%02d",cH,cM);tft.setTextColor(C_ACCENT,C_SURF);
  tft.setTextDatum(TR_DATUM);tft.drawString(buf,316,6,1);tft.setTextDatum(TL_DATUM);
  rB(TEST_RECT.x,TEST_RECT.y,TEST_RECT.w,TEST_RECT.h,6,C_RED);tft.setTextColor(C_WHITE,C_RED);tft.setTextSize(1);tft.setTextDatum(CC_DATUM);tft.drawString("Test",TEST_RECT.x+TEST_RECT.w/2,TEST_RECT.y+TEST_RECT.h/2,1);tft.setTextDatum(TL_DATUM);
  {
    // Status line: current period or after hours / weekend
    String st;uint16_t sc=C_WHITE;
    if(cDay==6)st="Weekend";
    else if(!a)st="After hours";
    else{
      bool fx=strcmp(TYPES[p],"break")==0||strcmp(TYPES[p],"lunch")==0;
      if(fx)st=String(strcmp(TYPES[p],"lunch")==0?"Lunch":"Break")+"  "+TIMES[p];
      else{
        int el=cH*60+cM-sMin(p);
        String sn=sName(p);if(sn.length()>8)sn=sn.substring(0,7);
        if(present[p]){sc=C_GREEN;st=String("P")+pNum(p)+" "+sn+" - Present "+TIMES[p];}
        else{
          String al=(el>=10)?"Escalated":((el>=5)?"Late":"Active");
          sc=(el>=5)?C_RED:C_ACCENT;
          st=String("P")+pNum(p)+" "+sn+" - "+al+" "+TIMES[p];
        }
      }
    }
    tft.setTextColor(sc,C_BG);tft.setTextSize(1);tft.setTextDatum(TL_DATUM);
    tft.drawString(st,4,34,1);tft.setTextDatum(TL_DATUM);
  }
  {
    // Full 12-period timetable
    int cw=100,ch=38,g=4,gy=3,y0=44;
    for(int i=0;i<PC;i++){
      int cx=4+(i%3)*(cw+g),cy=y0+(i/3)*(ch+gy);
      bool ib=strcmp(TYPES[i],"break")==0||strcmp(TYPES[i],"lunch")==0;
      bool cr=(i==p&&a);
      uint16_t bc=cr?tft.color565(45,20,5):(ib?C_DARKER:(i<p?C_CARD:C_BG));
      rB(cx,cy,cw,ch,4,bc);
      tft.setTextColor(cr?C_WHITE:C_WHITE,bc);tft.setTextSize(1);
      snprintf(buf,8,ib?(strcmp(TYPES[i],"lunch")==0?"Lun":"Brk"):"P%d",ib?0:pNum(i));
      tft.drawString(buf,cx+4,cy+2,1);
      tft.setTextColor(C_WHITE,bc);tft.drawString(TIMES[i],cx+22,cy+2,1);
      if(ib){tft.setTextColor(C_WHITE,bc);tft.setTextSize(1);tft.setTextDatum(CC_DATUM);tft.drawString(strcmp(TYPES[i],"lunch")==0?"Lunch":"Break",cx+cw/2,cy+ch/2+2,1);tft.setTextDatum(TL_DATUM);}
      else{String sn=subs[i];if(sn.length()==0)sn="Free";if(sn.length()>10)sn=sn.substring(0,9);tft.setTextColor(C_WHITE,bc);tft.setTextSize(2);tft.setTextDatum(CC_DATUM);tft.drawString(sn,cx+cw/2,cy+ch/2+2,1);tft.setTextDatum(TL_DATUM);}
    }
  }
  rB(REFRESH_RECT.x,REFRESH_RECT.y,REFRESH_RECT.w,REFRESH_RECT.h,4,C_DIM);tft.setTextColor(C_WHITE,C_DIM);tft.setTextSize(1);tft.setTextDatum(CC_DATUM);tft.drawString("Refr",REFRESH_RECT.x+REFRESH_RECT.w/2,REFRESH_RECT.y+REFRESH_RECT.h/2,1);
  rB(EDIT_RECT.x,EDIT_RECT.y,EDIT_RECT.w,EDIT_RECT.h,4,C_ACCENT);tft.setTextColor(C_WHITE,C_ACCENT);tft.drawString("Edit",EDIT_RECT.x+EDIT_RECT.w/2,EDIT_RECT.y+EDIT_RECT.h/2,1);tft.setTextDatum(TL_DATUM);
  rB(WIFI_DASH_RECT.x,WIFI_DASH_RECT.y,WIFI_DASH_RECT.w,WIFI_DASH_RECT.h,4,C_DIM);tft.setTextColor(C_WHITE,C_DIM);tft.drawString("WiFi",WIFI_DASH_RECT.x+WIFI_DASH_RECT.w/2,WIFI_DASH_RECT.y+WIFI_DASH_RECT.h/2,1);tft.setTextDatum(TL_DATUM);
}

void drE(){
  tft.fillScreen(C_BG);rB(4,4,56,24,6,C_DIM);
  tft.setTextColor(C_WHITE,C_DIM);tft.setTextSize(1);tft.setTextDatum(CC_DATUM);tft.drawString("Back",32,16,1);
  rB(ED_REFRESH_RECT.x,ED_REFRESH_RECT.y,ED_REFRESH_RECT.w,ED_REFRESH_RECT.h,6,C_ACCENT);
  tft.setTextColor(C_WHITE,C_ACCENT);tft.drawString("Refr",ED_REFRESH_RECT.x+ED_REFRESH_RECT.w/2,ED_REFRESH_RECT.y+ED_REFRESH_RECT.h/2,1);
  tft.setTextColor(C_WHITE,C_BG);tft.setTextSize(1);tft.setTextDatum(TC_DATUM);tft.drawString("Schedule",158,10,1);tft.setTextDatum(TL_DATUM);
  uint16_t pc=(cat==1)?C_ACCENT:C_DIM, mc=(cat==0)?C_ACCENT:C_DIM;
  rB(CAT_P_RECT.x,CAT_P_RECT.y,CAT_P_RECT.w,CAT_P_RECT.h,4,pc);rB(CAT_M_RECT.x,CAT_M_RECT.y,CAT_M_RECT.w,CAT_M_RECT.h,4,mc);
  tft.setTextColor(C_WHITE,pc);tft.setTextSize(1);tft.setTextDatum(CC_DATUM);tft.drawString("Primary",CAT_P_RECT.x+CAT_P_RECT.w/2,CAT_P_RECT.y+CAT_P_RECT.h/2,1);
  tft.setTextColor(C_WHITE,mc);tft.drawString("Above Mid",CAT_M_RECT.x+CAT_M_RECT.w/2,CAT_M_RECT.y+CAT_M_RECT.h/2,1);tft.setTextDatum(TL_DATUM);
  rB(TID_RECT.x,TID_RECT.y,TID_RECT.w,TID_RECT.h,4,C_DARKER);tft.setTextColor(C_WHITE,C_DARKER);tft.setTextSize(1);tft.setTextDatum(CC_DATUM);
  tft.drawString(teacherId.length()?teacherId:"Set ID",TID_RECT.x+TID_RECT.w/2,TID_RECT.y+TID_RECT.h/2,1);tft.setTextDatum(TL_DATUM);
  int cw=100,ch=44,g=4,y0=40;
  for(int i=0;i<PC;i++){int cx=4+(i%3)*(cw+g),cy=y0+(i/3)*(ch+g);
    bool ib=strcmp(TYPES[i],"break")==0||strcmp(TYPES[i],"lunch")==0;uint16_t bc=(i==eI)?C_ACCENT:(ib?C_DARKER:C_CARD);
    rB(cx,cy,cw,ch,4,bc);tft.setTextColor(C_WHITE,bc);tft.setTextSize(1);snprintf(buf,8,ib?(strcmp(TYPES[i],"lunch")==0?"Lun":"Brk"):"P%d",ib?0:pNum(i));tft.drawString(buf,cx+4,cy+4,1);
    tft.setTextColor(C_MUTED,bc);tft.drawString(TIMES[i],cx+20,cy+4,1);
    if(ib){tft.setTextColor(C_DIM,bc);tft.setTextSize(2);tft.setTextDatum(CC_DATUM);tft.drawString(strcmp(TYPES[i],"lunch")==0?"Lunch":"Break",cx+cw/2,cy+ch/2+2,1);tft.setTextDatum(TL_DATUM);}
    else{String sn=subs[i];if(sn.length()==0)sn="Free";if(sn.length()>10)sn=sn.substring(0,9);tft.setTextColor((i==eI)?C_WHITE:C_DIM,bc);tft.setTextSize(2);tft.setTextDatum(CC_DATUM);tft.drawString(sn,cx+cw/2,cy+ch/2+2,1);tft.setTextDatum(TL_DATUM);}
  }
}

void drK(){
  tft.fillScreen(C_BG);
  tft.setTextColor(C_WHITE,C_BG);tft.setTextSize(2);tft.setTextDatum(TC_DATUM);
  tft.drawString(kWifiPass?"WiFi password":"Enter class",160,4,1);tft.setTextDatum(TL_DATUM);
  rB(6,24,308,26,4,C_BG);dB(6,24,308,26,4,C_DIM);
  tft.setTextColor(C_ACCENT,C_BG);tft.setTextSize(2);tft.setTextDatum(CC_DATUM);
  String dn=kB;if(dn.length()==0)dn="|";tft.drawString(dn,160,37,1);tft.setTextDatum(TL_DATUM);
  int ky=52,kh=24,g=3,ng=12;
  const char* nr="1234567890";
  for(int c=0;c<10;c++){
    int cx=1+c*32,cy=ky;
    rB(cx,cy,29,kh,4,C_DARKER);
    tft.setTextColor(C_WHITE,C_DARKER);tft.setTextSize(1);tft.setTextDatum(CC_DATUM);
    char s[2]={nr[c],0};tft.drawString(s,cx+14,cy+kh/2,1);tft.setTextDatum(TL_DATUM);
  }
  const char* rw[3]={"ABCDEFGH","IJKLMNOP","QRSTUVWX"};
  const char* rl[3]={"abcdefgh","ijklmnop","qrstuvwx"};
  for(int r=0;r<3;r++){
    for(int c=0;c<8;c++){
      int cx=1+c*40,cy=ky+kh+ng+r*(kh+g);
      rB(cx,cy,37,kh,4,C_DARKER);
      tft.setTextColor(C_WHITE,C_DARKER);tft.setTextSize(1);tft.setTextDatum(CC_DATUM);
      char s[2]={capsMode?rw[r][c]:rl[r][c],0};tft.drawString(s,cx+18,cy+kh/2,1);tft.setTextDatum(TL_DATUM);
    }
  }
  int r4y=ky+kh+ng+3*(kh+g);
  rB(1,r4y,37,kh,4,C_DARKER);tft.setTextColor(C_WHITE,C_DARKER);tft.setTextSize(1);tft.setTextDatum(CC_DATUM);tft.drawString(capsMode?"Y":"y",19,r4y+kh/2,1);
  rB(41,r4y,37,kh,4,C_DARKER);tft.drawString(capsMode?"Z":"z",59,r4y+kh/2,1);
  rB(81,r4y,37,kh,4,C_DARKER);tft.drawString(capsMode?"ABC":"abc",99,r4y+kh/2,1);
  rB(120,r4y,37,kh,4,C_DARKER);tft.drawString("-",138,r4y+kh/2,1);
  rB(159,r4y,92,kh,4,C_DIM);tft.setTextColor(C_WHITE,C_DIM);tft.drawString("SPACE",205,r4y+kh/2,1);
  rB(BKSP_RECT.x,BKSP_RECT.y,BKSP_RECT.w,BKSP_RECT.h,4,C_DIM);tft.drawString("BKSP",BKSP_RECT.x+BKSP_RECT.w/2,BKSP_RECT.y+BKSP_RECT.h/2,1);tft.setTextDatum(TL_DATUM);
  rB(CANCEL_RECT.x,CANCEL_RECT.y,CANCEL_RECT.w,CANCEL_RECT.h,5,C_DIM);tft.setTextColor(C_WHITE,C_DIM);tft.setTextSize(1);tft.setTextDatum(CC_DATUM);tft.drawString("Cancel",CANCEL_RECT.x+CANCEL_RECT.w/2,CANCEL_RECT.y+CANCEL_RECT.h/2,1);
  rB(DONE_RECT.x,DONE_RECT.y,DONE_RECT.w,DONE_RECT.h,5,C_GREEN);tft.setTextColor(C_WHITE,C_GREEN);tft.drawString("Done",DONE_RECT.x+DONE_RECT.w/2,DONE_RECT.y+DONE_RECT.h/2,1);tft.setTextDatum(TL_DATUM);
}

// --- On-device WiFi setup (scan, pick, type password, connect) ---------------
void drWifi(){
  tft.fillScreen(C_BG);tft.fillRect(0,0,320,30,C_SURF);
  tft.setTextColor(C_WHITE,C_SURF);tft.setTextSize(2);tft.setTextDatum(TC_DATUM);tft.drawString("WiFi",160,6,1);
  rB(WIFI_BACK_RECT.x,WIFI_BACK_RECT.y,WIFI_BACK_RECT.w,WIFI_BACK_RECT.h,5,C_DIM);
  tft.setTextColor(C_WHITE,C_DIM);tft.setTextSize(1);tft.setTextDatum(CC_DATUM);tft.drawString("Back",WIFI_BACK_RECT.x+WIFI_BACK_RECT.w/2,WIFI_BACK_RECT.y+WIFI_BACK_RECT.h/2,1);
  rB(WIFI_SCAN_RECT.x,WIFI_SCAN_RECT.y,WIFI_SCAN_RECT.w,WIFI_SCAN_RECT.h,5,C_ACCENT);
  tft.setTextColor(C_WHITE,C_ACCENT);tft.drawString(wifiScanning?"Scan...":"Scan",WIFI_SCAN_RECT.x+WIFI_SCAN_RECT.w/2,WIFI_SCAN_RECT.y+WIFI_SCAN_RECT.h/2,1);
  tft.setTextDatum(TL_DATUM);
  if(wifiScanning){
    tft.setTextColor(C_MUTED,C_BG);tft.setTextSize(1);tft.setTextDatum(CC_DATUM);tft.drawString("Scanning for networks...",160,120,1);tft.setTextDatum(TL_DATUM);
    return;
  }
  int y=38;
  String curSsid=(WiFi.status()==WL_CONNECTED)?String(WiFi.SSID()):String("");
  for(int i=0;i<wCount && y+26<=232;i++){
    bool isCur=(curSsid.length()>0 && wNet[i]==curSsid);
    uint16_t bc=isCur?tft.color565(9,34,20):((i%2)?C_BG:C_CARD);
    rB(2,y,316,24,4,bc);
    dB(2,y,316,24,4,isCur?C_GREEN:C_DARKER);
    tft.setTextColor(C_WHITE,bc);tft.setTextSize(1);tft.setTextDatum(TL_DATUM);
    if(wSec[i])tft.drawString("\x7f",8,y+8,1);
    int tx=wSec[i]?18:8;
    String nm=wNet[i];if(nm.length()>16)nm=nm.substring(0,15);
    tft.drawString(nm,tx,y+8,1);
    int bars=(wRssi[i]<=-85)?0:(wRssi[i]<=-75)?1:(wRssi[i]<=-67)?2:(wRssi[i]<=-58)?3:4;
    int rx=296;
    for(int b=0;b<4;b++){int bh=4+b*3;tft.fillRect(rx,y+14-bh,4,bh,(b<bars)?C_ACCENT:C_DARKER);rx-=6;}
    if(isCur){tft.setTextColor(C_GREEN,bc);tft.drawString("connected",220,y+8,1);}
    else if(wSaved[i])tft.setTextColor(C_GREEN,bc),tft.drawString("saved",248,y+8,1);
    y+=26;
  }
  if(wCount==0){
    tft.setTextColor(C_MUTED,C_BG);tft.setTextDatum(CC_DATUM);tft.drawString("Press Scan for nearby networks",160,120,1);tft.setTextDatum(TL_DATUM);
  }
  if(wifiMsg.length()>0 && millis()<wifiMsgUntil){
    tft.setTextColor(C_ACCENT,C_BG);tft.setTextDatum(CC_DATUM);tft.setTextSize(1);tft.drawString(wifiMsg,160,224,1);tft.setTextDatum(TL_DATUM);
  }
  // Bottom line: current link + LAN IP, so the browser manager address is
  // always visible right on the device.
  tft.setTextDatum(CC_DATUM);tft.setTextSize(1);
  if(WiFi.status()==WL_CONNECTED){
    String ln=WiFi.SSID()+" "+WiFi.localIP().toString();
    if(ln.length()>34)ln=ln.substring(0,33);
    tft.setTextColor(C_GREEN,C_BG);tft.drawString(ln,160,236,1);
  }else{
    tft.setTextColor(C_MUTED,C_BG);tft.drawString("AP:TeacherAlarm-Setup 192.168.4.1",160,236,1);
  }
  tft.setTextDatum(TL_DATUM);
}

void doWifiScan(){
  wifiScanning=true;wCount=0;wifiMsg="";drWifi();
  wifiBusy=true;
  wmTakeWifi();
  WiFi.scanDelete();
  int n=WiFi.scanNetworks();
  wCount=0;
  for(int i=0;i<n && wCount<24;i++){
    String ssid=WiFi.SSID(i);
    if(ssid.length()==0)continue;
    wNet[wCount]=ssid;wRssi[wCount]=WiFi.RSSI(i);
    wSec[wCount]=(WiFi.encryptionType(i)!=WIFI_AUTH_OPEN);
    wSaved[wCount]=wifiHasSaved(ssid.c_str());
    wCount++;
  }
  WiFi.scanDelete();
  wmGiveWifi();
  wifiScanning=false;
  drWifi();
}

void wifiConnectSelected(const char* ssid, const char* pass){
  if(ssid&&*ssid)wifiSaveNetwork(ssid,pass);
  wifiBusy=true;
  wmBeginJoin(ssid, pass?pass:"", String("Connecting to ")+ssid+"...");
  wifiMsg="Connecting...";wifiMsgUntil=millis()+1800;
  delay(1200);
  wifiMsg="";
  sc=SC_D;drD();
}

void oWifi(uint16_t x,uint16_t y){
  if(WIFI_BACK_RECT.contains(x,y)){wifiBusy=false;wifiMsg="";sc=SC_D;drD();return;}
  if(WIFI_SCAN_RECT.contains(x,y)){doWifiScan();return;}
  static unsigned long lastTapMs=0;static int lastTapIdx=-1;
  String curSsid=(WiFi.status()==WL_CONNECTED)?String(WiFi.SSID()):String("");
  int y0=38;
  for(int i=0;i<wCount && y0+26<=232;i++){
    Rect row={(int16_t)2,(int16_t)y0,(int16_t)316,(int16_t)24};
    if(row.contains(x,y)){
      bool isCur=(curSsid.length()>0 && wNet[i]==curSsid);
      // Double-tap the green (connected) network to disconnect from it.
      if(isCur){
        if(i==lastTapIdx && millis()-lastTapMs<600){
          lastTapIdx=-1;lastTapMs=0;
          wifiBusy=true;
          wmDoDisconnect(45000);
          wifiMsg="Disconnected";wifiMsgUntil=millis()+1800;
          drWifi();
        }else{lastTapIdx=i;lastTapMs=millis();}
        return;
      }
      if(wSec[i]&&!wSaved[i]){wSelSsid=wNet[i];kWifiPass=true;kB="";sc=SC_K;drK();}
      else{wifiConnectSelected(wNet[i].c_str(), wSaved[i]?wifiPassFor(wNet[i].c_str()).c_str():"");}
      return;
    }
    y0+=26;
  }
}

void drPrompt(){
  tft.fillScreen(C_BG);
  tft.setTextColor(C_WHITE,C_BG);tft.setTextDatum(CC_DATUM);tft.setTextSize(2);
  tft.drawString("GO TO",160,40,1);
  String s=alarmSubj;if(s.length()>14)s=s.substring(0,13);
  tft.setTextSize(4);tft.drawString(s,160,80,1);
  rB(PRESENT_RECT.x,PRESENT_RECT.y,PRESENT_RECT.w,PRESENT_RECT.h,6,C_GREEN);
  tft.setTextColor(C_WHITE,C_GREEN);tft.setTextSize(2);tft.setTextDatum(CC_DATUM);
  tft.drawString("I have entered",PRESENT_RECT.x+PRESENT_RECT.w/2,PRESENT_RECT.y+PRESENT_RECT.h/2,1);
  rB(PROMPT_BACK_RECT.x,PROMPT_BACK_RECT.y,PROMPT_BACK_RECT.w,PROMPT_BACK_RECT.h,6,C_DIM);
  tft.setTextColor(C_WHITE,C_DIM);tft.setTextSize(1);
  tft.drawString("Back",PROMPT_BACK_RECT.x+PROMPT_BACK_RECT.w/2,PROMPT_BACK_RECT.y+PROMPT_BACK_RECT.h/2,1);
  tft.setTextDatum(TL_DATUM);
}

void oDT(uint16_t x,uint16_t y){
  // Prompt after the first alert: "I have entered" marks present, "Back" returns
  // to the timetable without marking. It stays until the teacher chooses.
  if(presentPrompt){
    if(PRESENT_RECT.contains(x,y)){markPresent();}
    presentPrompt=false;promptDrawn=false;alarmDrawn=false;
    drD();
    return;
  }
  // While the alert is showing, any touch skips to the persistent prompt.
  if(alarmOn){
    alarmOn=false;alarmBlink=false;alarmDrawn=false;
    presentPrompt=true;promptDrawn=false;
    drPrompt();
    return;
  }
  if(REFRESH_RECT.contains(x,y)){Serial.println("REFRESH pressed");needRefresh=true;drD();return;}
  if(WIFI_DASH_RECT.contains(x,y)){wifiMsg="";wifiBusy=true;sc=SC_WIFI;drWifi();return;}
  if(TEST_RECT.contains(x,y)){testAlarmMs=millis();return;}
  if(EDIT_RECT.contains(x,y)){sc=SC_E;eI=-1;drE();return;}
}
void oET(uint16_t x,uint16_t y){
  // Back is tested FIRST and owns a slightly larger hit box than it draws.
  // Previously the period-card loop ran first and the Back check was last, so
  // any touch jitter near the top-left corner opened Period 1's keyboard
  // instead of going back.
  const Rect backButton={0,0,62,34};
  if(backButton.contains(x,y)){sc=SC_D;needRefresh=true;drD();return;}
  if(ED_REFRESH_RECT.contains(x,y)){needRefresh=true;drE();return;}
  if(CAT_P_RECT.contains(x,y)){cat=1;saveS();uploadStructure();drE();return;}
  if(CAT_M_RECT.contains(x,y)){cat=0;saveS();uploadStructure();drE();return;}
  if(TID_RECT.contains(x,y)){kB=teacherId;kEditTid=true;sc=SC_K;drK();return;}
  const int cw=100,ch=44,g=4,y0=40;
  if(y<y0)return;                 // dead band between the header row and cards
  for(int id=0;id<PC;id++){
    Rect card={(int16_t)(4+(id%3)*(cw+g)),(int16_t)(y0+(id/3)*(ch+g)),(int16_t)cw,(int16_t)ch};
    if(!card.contains(x,y))continue;
    if(strcmp(TYPES[id],"break")==0||strcmp(TYPES[id],"lunch")==0)return;
    eI=id;kB=subs[eI];sc=SC_K;drK();
    return;
  }
}
void oKT(uint16_t x,uint16_t y){
  if(DONE_RECT.contains(x,y)){
    if(kWifiPass){String p=kB;kWifiPass=false;wifiConnectSelected(wSelSsid.c_str(),p.c_str());return;}
    if(kEditTid){teacherId=kB;kEditTid=false;saveS();sc=SC_E;drE();return;}
    subs[eI]=kB;saveS();uploadSlot(eI);sc=SC_E;drE();return;
  }
  if(CANCEL_RECT.contains(x,y)){
    if(kWifiPass){kWifiPass=false;sc=SC_WIFI;drWifi();return;}
    sc=SC_E;drE();return;
  }
  if(BKSP_RECT.contains(x,y)){if(kB.length()>0)kB.remove(kB.length()-1);drK();return;}
  const int ky=52,kh=24,g=3,ng=12;
  const char* nr="1234567890";
  for(int c=0;c<10;c++){
    Rect key={(int16_t)(1+c*32),(int16_t)ky,29,(int16_t)kh};
    if(key.contains(x,y)){kB+=nr[c];drK();return;}
  }
  const char* rw[3]={"ABCDEFGH","IJKLMNOP","QRSTUVWX"};
  const char* rl[3]={"abcdefgh","ijklmnop","qrstuvwx"};
  for(int r=0;r<3;r++){
    for(int c=0;c<8;c++){
      Rect key={(int16_t)(1+c*40),(int16_t)(ky+kh+ng+r*(kh+g)),37,(int16_t)kh};
      if(key.contains(x,y)){kB+=capsMode?rw[r][c]:rl[r][c];drK();return;}
    }
  }
  Rect yKey={1,BKSP_RECT.y,37,24};
  Rect zKey={41,BKSP_RECT.y,37,24};
  Rect shiftKey={81,BKSP_RECT.y,37,24};
  Rect hyphenKey={120,BKSP_RECT.y,37,24};
  Rect spaceKey={159,BKSP_RECT.y,92,24};
  if(yKey.contains(x,y)){kB+=capsMode?'Y':'y';drK();return;}
  if(zKey.contains(x,y)){kB+=capsMode?'Z':'z';drK();return;}
  if(shiftKey.contains(x,y)){capsMode=!capsMode;drK();return;}
  if(hyphenKey.contains(x,y)){kB+='-';drK();return;}
  if(spaceKey.contains(x,y)){kB+=' ';drK();return;}
}

void hT(){
  uint16_t x,y;
  if(!readTap(&x,&y))return;
  switch(sc){
    case SC_W:sc=SC_D;drD();return;
    case SC_D:oDT(x,y);return;
    case SC_E:oET(x,y);return;
    case SC_K:oKT(x,y);return;
    case SC_WIFI:oWifi(x,y);return;
    default:return;
  }
}

// Pull the bottom timetable horizontally to scroll through all 12 periods.
// Returns true if the touch was consumed by the drag.

void hB(){
  static unsigned long last=0;
  if(digitalRead(0)==LOW){
    if(last==0)last=millis();
    unsigned long held=millis()-last;
    if(held>500&&sc==SC_W){
      // Long press on welcome: enter calibration
      if(calibrateTouch())Serial.println("Calibration saved");
      drW();
      last=millis();
      return;
    }
  }else last=0;
}

void setup(){
  Serial.begin(115200);delay(300);Serial.println("===== TEACHER DASHBOARD =====");
  pinMode(0,INPUT_PULLUP);
  // Backlight: drive BOTH common CYD pins (21 and 32); the connected one lights.
  pinMode(21,OUTPUT);digitalWrite(21,HIGH);
  pinMode(TFT_BL,OUTPUT);digitalWrite(TFT_BL,HIGH);
  tft.init();tft.setRotation(1);
  tft.writecommand(TFT_MADCTL);tft.writedata(0x68);
  tft.fillScreen(C_BG);
  // Boot proof: red flash confirms the panel is alive and wired right.
  tft.fillScreen(TFT_RED);delay(300);tft.fillScreen(C_BG);
  Serial.printf("Display: %dx%d\n",tft.width(),tft.height());
  SPI.begin(XPT_CLK,XPT_MISO,XPT_MOSI,XPT_CS);
  if(touch.begin()){SPI.end();SPI.begin(XPT_CLK,XPT_MISO,XPT_MOSI,XPT_CS);touch.setRotation(1);Serial.println("Touch: OK");}
  else Serial.println("Touch: FAIL");
  loadS();bootMs=millis();
  if(!loadCalibration()){
    Serial.println("No calibration saved - touch to begin calibration");
    tft.fillScreen(C_BG);
    tft.setTextDatum(MC_DATUM);tft.setTextColor(C_WHITE,C_BG);tft.setTextSize(1);
    tft.drawString("Touch screen to calibrate",160,110,1);tft.setTextDatum(TL_DATUM);
    // Time-boxed wait: never hang on a dead/missing touch panel.
    int waitMs=0;while(!rawTouchDown()&&waitMs<8000){delay(10);waitMs+=10;}
    if(rawTouchDown()){
      waitForRelease();
      if(!calibrateTouch())Serial.println("Calibration failed; using fallback values");
    }else{
      Serial.println("Touch timeout; using fallback calibration");
    }
  }

  dataMux=xSemaphoreCreateMutex();
  upQ=xQueueCreate(16,sizeof(UpJob));
  presentQ=xQueueCreate(8,sizeof(int));

  wmInitRoutes();
  initNet();
  // Core 0 = WiFi/TLS/websocket. Core 1 = display + touch. This is the actual
  // fix for the lag: HTTPS handshakes no longer run inside loop().
  xTaskCreatePinnedToCore(netTask,"net",8192,nullptr,1,&netTaskH,0);

  drW();
}

void loop(){
  static unsigned long lastTick=0;
  static int lastDrawnP=-2,lastDrawnDay=-2,lastDrawnM=-2;
  static bool lastNetOK=false, lastLit=false;

  hT();hB();

  // Pull in anything the network task fetched (UI thread owns subs[]).
  // Never overwrite a slot/present bit that still has an un-synced local edit.
  if(applyPending){
    applyPending=false;
    bool changed=false, presentChanged=false;
    if(dataMux) xSemaphoreTake(dataMux, portMAX_DELAY);
    for(int i=0;i<PC;i++){
      if(!(dirtySlotsMask & (1U<<i)) && subs[i]!=cloudSubs[i]){subs[i]=cloudSubs[i];changed=true;}
      if(!(dirtyPresentMask & (1U<<i)) && present[i]!=cloudPresent[i]){present[i]=cloudPresent[i];presentChanged=true;}
    }
    if(cloudCat>=0 && cloudCat!=cat){ cat=cloudCat; changed=true; }
    if(dataMux) xSemaphoreGive(dataMux);
    if(changed){ saveS(); cloudChanged=true; }
    if(presentChanged) cloudChanged=true;
  }

  if(netOK!=lastNetOK){
    lastNetOK=netOK;
    if(sc==SC_W)drW(); else if(sc==SC_D)drTop();
  }

  if(millis()-lastTick>=200){
    lastTick=millis();
    tick2();
    int p=cPer();
    bool isPeriod=p>=0&&strcmp(TYPES[p],"period")==0;
    bool hasSubj=isPeriod&&subs[p].length()>0;
    if(testAlarmMs){
      // Sample alert: fire regardless of period/subject for ~5s.
      if(millis()-testAlarmMs>5000){testAlarmMs=0;alarmOn=false;alarmBlink=false;}
      else{alarmOn=true;alarmBlink=false;alarmSubj=testAlarmSubj;alarmStart=millis();alarmDrawn=false;}
    }
    // Only alarm when the teacher is NOT already marked present for this period.
    if(isPeriod&&hasSubj&&!present[p]&&p!=lastPeriod){alarmOn=true;alarmBlink=false;alarmSubj=subs[p];alarmStart=millis();alarmDrawn=false;}
    if(!isPeriod||!hasSubj||present[p]){if(!testAlarmMs){alarmOn=false;alarmBlink=false;}}
    if(alarmOn){
      int el=cH*60+cM-sMin(p);
      if(el>=5)alarmBlink=true;
      // Alerts live for at most 10 seconds - then they turn themselves off,
      // even when the teacher is "late". They can be dismissed earlier by touch.
      if(!testAlarmMs&&millis()-alarmStart>10000)alarmOn=false;
    }
    lastPeriod=p;
    // When the first alert ends, drop into the persistent "I have entered" prompt
    // instead of going straight back to the timetable.
    if(!alarmOn && alarmOnPrev && sc==SC_D && !presentPrompt){presentPrompt=true;promptDrawn=false;}
    alarmOnPrev=alarmOn;

    if(alarmOn){
      if(alarmBlink&&millis()-blinkMs>400){blinkMs=millis();alarmBlinkState=!alarmBlinkState;}
      bool lit=!alarmBlink||alarmBlinkState;
      // Only repaint when the blink state actually flips (was every second).
      if(!alarmDrawn||lit!=lastLit){
        alarmDrawn=true;lastLit=lit;
        tft.fillScreen(lit?C_RED:C_BG);
        tft.setTextColor(C_WHITE,lit?C_RED:C_BG);tft.setTextDatum(CC_DATUM);tft.setTextSize(2);
        tft.drawString("GO TO",160,54,1);
        String s=alarmSubj;if(s.length()>14)s=s.substring(0,13);
        tft.setTextSize(4);tft.drawString(s,160,100,1);
        tft.setTextSize(2);
        if(alarmBlink)tft.drawString("LATE!",160,142,1);
        tft.setTextDatum(TL_DATUM);
      }
    }else if(presentPrompt){
      if(!promptDrawn){promptDrawn=true;drPrompt();}
    }else{
      if(alarmDrawn){alarmDrawn=false;if(sc==SC_D){drD();lastDrawnP=p;lastDrawnDay=cDay;lastDrawnM=cM;}else if(sc==SC_E)drE();}
      if(sc==SC_D){
        if(cloudChanged||p!=lastDrawnP||cDay!=lastDrawnDay){
          cloudChanged=false;
          drD();lastDrawnP=p;lastDrawnDay=cDay;lastDrawnM=cM;
        }else if(cM!=lastDrawnM){
          lastDrawnM=cM;
          drTop();                    // cheap: just the status bar
        }
      }else if(sc==SC_E && cloudChanged){
        cloudChanged=false;
        drE();
      }
    }
  }
  delay(2);
}
