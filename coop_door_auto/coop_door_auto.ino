// Coop door Wi-Fi control with AUTOMATIC MODE: Arduino Nano ESP32 + Pololu G2 18v17
//
// Runs entirely on battery. The ESP32 creates its own Wi-Fi network.
// Join "CoopDoor" from your phone and open http://192.168.4.1.
//
// The page has three parts:
//   1. Manual control: OPEN / CLOSE / STOP (hold to move, or tap to run).
//   2. Status: motion, door position, motor current, faults.
//   3. Automatic mode: the door opens after sunrise and closes after sunset
//      (NOAA solar equations, no internet needed), or at fixed times you choose.
//
// No real-time clock is fitted yet, so the ESP32 gets the time from your phone
// whenever you open the page. If the battery is disconnected, the clock is lost
// and automatic mode pauses safely until a phone opens the page again.
//
// The door has no limit switches yet, so its position is tracked by timing:
// set the "Open time" and "Close time" sliders to exactly one full open and one
// full close before using automatic
// mode. If the door position is ever uncertain, automatic mode pauses and asks
// you to confirm whether the door is open or closed.
//
// Arduino IDE: Tools > Pin Numbering > "By Arduino pin (default)"

#include <WiFi.h>
#include <WebServer.h>
#include <ArduinoOTA.h>
#include <Preferences.h>
#include <time.h>
#include <sys/time.h>
#include <math.h>

// ---- Wi-Fi settings (password must be at least 8 characters) ----
const char* AP_SSID  = "CoopDoor";
const char* AP_PASS  = "chickens123";
const char* OTA_NAME = "coop-door";

// ---- Time zone: US Eastern with daylight saving (New Hampshire) ----
const char* TZ_RULE = "EST5EDT,M3.2.0,M11.1.0";

// ---- Pins ----
const int PIN_PWM        = D9;   // G2 PWM  (speed)
const int PIN_DIR        = D8;   // G2 DIR  (direction)
const int PIN_SLP        = A2;   // G2 SLP  (HIGH = driver on, LOW = sleep)
const int PIN_FLT        = A3;   // G2 FLT  (LOW = driver fault)
const int PIN_CS         = A0;   // G2 CS   (current sense, analog)
const int PIN_LIMIT_OPEN = D3;   // open limit switch: COM to GND, NO to this pin (optional)
const int PIN_LIMIT_SHUT = D4;   // closed limit switch: COM to GND, NO to this pin (optional)
// Limit switches are optional. If none are wired, the pins read "not pressed".

// ---- Safety settings ----
const unsigned long HARD_LIMIT_MS   = 20000; // absolute maximum run time for any move
const unsigned long HOLD_TIMEOUT_MS = 600;   // HOLD mode stops if the phone goes quiet this long
const unsigned long AUTO_CHECK_MS   = 2000;  // how often automatic mode re-checks the schedule
const int RAMP_STEP = 5;                     // PWM change per ramp tick (smaller = gentler)
const unsigned long RAMP_TICK_MS = 10;

enum Move { STOPPED, OPENING, CLOSING };
enum DoorPos { POS_UNKNOWN = 0, POS_OPEN = 1, POS_CLOSED = 2 };
enum Sched { SCHED_SUN = 0, SCHED_FIXED = 1 };

// ---- Motor state ----
Move moveState = STOPPED;
bool holdMode = true;
bool autoMove = false;           // true while a move started by automatic mode is running
int speedPct = 60;               // 10-100 %
unsigned long travelUpMs = 5200;   // time for one full OPEN (lifting the door against gravity)
unsigned long travelDownMs = 5000; // time for one full CLOSE (gravity helps)
bool linkTimes = true;             // keep open time = close time + linkGapMs
unsigned long linkGapMs = 500;     // how much longer opening takes than closing (typed on the page)

// When the times are linked, the open time always follows the close time plus the gap.
void applyLink() {
  if (!linkTimes) return;
  unsigned long maxDown = HARD_LIMIT_MS - linkGapMs;
  if (travelDownMs > maxDown) travelDownMs = maxDown;
  travelUpMs = travelDownMs + linkGapMs;
}
bool swapDir = false;            // flips which motor direction counts as OPEN
int currentPwm = 0, targetPwm = 0;
unsigned long moveStart = 0, lastKeepAlive = 0, lastRamp = 0;
bool fault = false;
String lastEvent = "Ready";
DoorPos doorPos = POS_UNKNOWN;   // tracked position, saved so it survives a restart

// ---- Automatic mode settings (all saved) ----
bool autoOn = false;
bool dryRun = false;             // true = show what it would do, never move the motor
int schedType = SCHED_SUN;
int openOffsetMin = 15;          // open this many minutes after sunrise
int closeOffsetMin = 30;         // close this many minutes after sunset (birds roost at dusk)
float latitude = 43.21f;         // Concord, NH (client's area). North positive.
float longitude = -71.54f;       // West negative.
int fixedOpenMin = 7 * 60;       // fixed schedule, minutes after midnight
int fixedCloseMin = 17 * 60;

// ---- Automatic mode runtime state ----
bool haveLastDesired = false;
bool lastDesired = false;
bool overrideOn = false;         // a manual move pauses automatic mode until the next scheduled change
bool dryLogged = false;
String autoStatus = "Off";
unsigned long lastAutoCheck = 0;

WebServer server(80);
Preferences prefs;

// ======================= Helpers =======================

bool openLimitPressed() { return digitalRead(PIN_LIMIT_OPEN) == LOW; }
bool shutLimitPressed() { return digitalRead(PIN_LIMIT_SHUT) == LOW; }

// Limit switches, when fitted, always win over the tracked position.
DoorPos currentPos() {
  if (openLimitPressed()) return POS_OPEN;
  if (shutLimitPressed()) return POS_CLOSED;
  return doorPos;
}

void setPos(DoorPos p) {
  if (p == doorPos) return;
  doorPos = p;
  prefs.putUChar("pos", (uint8_t)p);
}

// Approximate motor current from the G2's CS pin (about 20 mV/A plus ~50 mV offset).
float readAmps() {
  int mv = analogReadMilliVolts(PIN_CS);
  float amps = (mv - 50) / 20.0;
  return amps < 0 ? 0 : amps;
}

const char* moveName() {
  if (moveState == OPENING) return "OPENING";
  if (moveState == CLOSING) return "CLOSING";
  return "STOPPED";
}

String positionName() {
  if (openLimitPressed()) return "OPEN (limit switch)";
  if (shutLimitPressed()) return "CLOSED (limit switch)";
  if (doorPos == POS_OPEN) return "OPEN (by travel time)";
  if (doorPos == POS_CLOSED) return "CLOSED (by travel time)";
  return "Unknown";
}

// ======================= Clock =======================

bool clockValid() { return time(nullptr) > 1735689600; }   // after 2025-01-01

String fmtTime(time_t t) {
  struct tm lt;
  localtime_r(&t, &lt);
  char buf[16];
  strftime(buf, sizeof(buf), "%I:%M %p", &lt);
  String s(buf);
  if (s.startsWith("0")) s.remove(0, 1);
  return s;
}

String fmtNow() {
  if (!clockValid()) return "not set";
  time_t now = time(nullptr);
  struct tm lt;
  localtime_r(&now, &lt);
  char buf[32];
  strftime(buf, sizeof(buf), "%a %b %d, ", &lt);
  return String(buf) + fmtTime(now);
}

// Days since 1970-01-01 for a calendar date (proleptic Gregorian).
long daysFromCivil(int y, unsigned m, unsigned d) {
  y -= (m <= 2);
  long era = (y >= 0 ? y : y - 399) / 400;
  unsigned yoe = (unsigned)(y - era * 400);
  unsigned mp = (m > 2) ? m - 3 : m + 9;
  unsigned doy = (153 * mp + 2) / 5 + d - 1;
  unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return era * 146097 + (long)doe - 719468;
}

// ======================= Sunrise / sunset (NOAA) =======================
// Same method as our Python prototype. Returns 0 normally, -1 if the sun never
// rises that day (polar night), +1 if it never sets (midnight sun).
int sunTimes(time_t now, time_t& rise, time_t& set_) {
  struct tm lt;
  localtime_r(&now, &lt);
  int year = lt.tm_year + 1900;
  bool leap = (year % 4 == 0 && year % 100 != 0) || (year % 400 == 0);
  double g = 2.0 * M_PI / (leap ? 366.0 : 365.0) * (lt.tm_yday);   // fractional year (radians)

  double eqtime = 229.18 * (0.000075 + 0.001868 * cos(g) - 0.032077 * sin(g)
                            - 0.014615 * cos(2 * g) - 0.040849 * sin(2 * g));
  double decl = 0.006918 - 0.399912 * cos(g) + 0.070257 * sin(g)
              - 0.006758 * cos(2 * g) + 0.000907 * sin(2 * g)
              - 0.002697 * cos(3 * g) + 0.00148 * sin(3 * g);

  double latR = latitude * M_PI / 180.0;
  // 90.833 deg zenith accounts for atmospheric refraction and the sun's radius
  double cosHa = cos(90.833 * M_PI / 180.0) / (cos(latR) * cos(decl)) - tan(latR) * tan(decl);
  if (cosHa > 1)  return -1;
  if (cosHa < -1) return 1;
  double ha = acos(cosHa) * 180.0 / M_PI;

  double midnightUtc = (double)daysFromCivil(year, lt.tm_mon + 1, lt.tm_mday) * 86400.0;
  rise = (time_t)(midnightUtc + (720.0 - 4.0 * (longitude + ha) - eqtime) * 60.0);
  set_ = (time_t)(midnightUtc + (720.0 - 4.0 * (longitude - ha) - eqtime) * 60.0);
  return 0;
}

// Fills in today's open and close times. Returns whether the door should be open now.
// special: 0 normal, -1 polar night (stay closed), +1 midnight sun (stay open).
bool scheduleNow(time_t now, time_t& openAt, time_t& closeAt, time_t& rise, time_t& set_, int& special) {
  special = 0;
  rise = set_ = 0;
  if (schedType == SCHED_SUN) {
    special = sunTimes(now, rise, set_);
    if (special == -1) return false;
    if (special == 1) return true;
    openAt = rise + (time_t)openOffsetMin * 60;
    closeAt = set_ + (time_t)closeOffsetMin * 60;
  } else {
    struct tm m;
    localtime_r(&now, &m);
    m.tm_hour = 0; m.tm_min = 0; m.tm_sec = 0; m.tm_isdst = -1;
    time_t midnight = mktime(&m);
    openAt = midnight + (time_t)fixedOpenMin * 60;
    closeAt = midnight + (time_t)fixedCloseMin * 60;
  }
  return openAt <= now && now < closeAt;
}

// ======================= Motor =======================

void stopMotor(const String& why) {
  moveState = STOPPED;
  autoMove = false;
  targetPwm = 0;
  currentPwm = 0;
  analogWrite(PIN_PWM, 0);
  digitalWrite(PIN_SLP, LOW);
  lastEvent = why;
  Serial.println("STOP: " + why);
}

// hold = runs only while the button is held; isAuto = started by automatic mode
void startMove(Move m, bool hold, bool isAuto) {
  if (fault) { lastEvent = "Driver fault: press STOP to clear, then try again"; return; }
  if (m == OPENING && openLimitPressed()) { lastEvent = "Already at the OPEN limit"; return; }
  if (m == CLOSING && shutLimitPressed()) { lastEvent = "Already at the CLOSED limit"; return; }
  // A timed run would push into the end of travel, so don't repeat a full run in the same direction.
  if (!hold && m == OPENING && currentPos() == POS_OPEN) { lastEvent = "Door is already open (use Hold to adjust)"; return; }
  if (!hold && m == CLOSING && currentPos() == POS_CLOSED) { lastEvent = "Door is already closed (use Hold to adjust)"; return; }

  if (!isAuto && autoOn) overrideOn = true;   // manual control takes priority until the next scheduled change

  if (moveState != STOPPED && moveState != m) {   // reversing: stop briefly first
    analogWrite(PIN_PWM, 0);
    currentPwm = 0;
    delay(150);
  }
  bool dirHigh = (m == OPENING);
  if (swapDir) dirHigh = !dirHigh;
  digitalWrite(PIN_DIR, dirHigh ? HIGH : LOW);
  digitalWrite(PIN_SLP, HIGH);

  setPos(POS_UNKNOWN);          // if power is lost mid-move, we restart knowing the position is uncertain
  moveState = m;
  holdMode = hold;
  autoMove = isAuto;
  targetPwm = map(constrain(speedPct, 10, 100), 0, 100, 0, 255);
  moveStart = millis();
  lastKeepAlive = millis();
  String how;
  if (hold) how = " (hold)";
  else how = String(" (") + (isAuto ? "automatic, " : "tap, ") +
             String((m == OPENING ? travelUpMs : travelDownMs) / 1000.0, 1) + " s)";
  lastEvent = String(moveName()) + how;
  Serial.println("MOVE: " + lastEvent);
}

// ======================= Automatic mode =======================

void autoTick() {
  if (!autoOn) { autoStatus = "Off"; return; }
  if (!clockValid()) { autoStatus = "Waiting for the clock: open this page on your phone to set it"; return; }

  time_t now = time(nullptr), openAt = 0, closeAt = 0, rise, set_;
  int special;
  bool desired = scheduleNow(now, openAt, closeAt, rise, set_, special);

  if (!haveLastDesired || desired != lastDesired) {   // a scheduled change has happened
    if (haveLastDesired) overrideOn = false;
    lastDesired = desired;
    haveLastDesired = true;
    dryLogged = false;
  }
  String want = desired ? "OPEN" : "CLOSED";

  if (moveState != STOPPED) { autoStatus = "Moving"; return; }
  if (fault) { autoStatus = "Paused: driver fault. Press STOP to clear it."; return; }
  if (overrideOn) { autoStatus = "Paused by a manual move. Resumes at the next scheduled change."; return; }

  DoorPos p = currentPos();
  if ((desired && p == POS_OPEN) || (!desired && p == POS_CLOSED)) {
    autoStatus = "Door is " + want + ", as scheduled";
    return;
  }
  if (dryRun) {
    if (!dryLogged) { lastEvent = String("Dry run: would ") + (desired ? "OPEN" : "CLOSE") + " the door now"; dryLogged = true; }
    autoStatus = "Dry run: door should be " + want + " now (motor not moved)";
    return;
  }
  if (p == POS_UNKNOWN) {
    autoStatus = "Paused: door position unknown. Tap 'Door is open' or 'Door is closed' below.";
    return;
  }
  startMove(desired ? OPENING : CLOSING, false, true);
  autoStatus = String("Automatically ") + (desired ? "opening" : "closing");
}

// ======================= Web page =======================

const char PAGE[] PROGMEM = R"HTML(
<!DOCTYPE html><html><head><meta name="viewport" content="width=device-width, initial-scale=1, user-scalable=no">
<title>Coop Door</title>
<style>
body{font-family:sans-serif;max-width:440px;margin:16px auto;padding:0 16px;-webkit-user-select:none;user-select:none}
h3{margin:22px 0 6px}
button{width:100%;font-size:26px;padding:22px;margin:7px 0;border:0;border-radius:12px;color:#fff;touch-action:none}
.o{background:#2e7d32}.c{background:#1565c0}.s{background:#c62828;font-size:30px}
.o:active,.c:active{filter:brightness(0.8)}
button.sm{font-size:16px;padding:11px;margin:5px 0;background:#4a3218;touch-action:manipulation}
.pair{display:flex;gap:8px}.pair button{flex:1}
.box{background:#f2f2f2;border-radius:12px;padding:12px;margin:12px 0;font-size:17px;line-height:1.7}
.auto{background:#f8f1ea;border:2px solid #4a3218;border-radius:12px;padding:12px;font-size:16px;line-height:1.6}
.st{background:#4a3218;color:#f8f1ea;border-radius:8px;padding:8px 10px;margin:8px 0;font-weight:bold}
.row{display:flex;gap:10px;align-items:center;margin:10px 0;font-size:17px;flex-wrap:wrap}
input[type=range]{flex:1}
input[type=number]{width:64px;font-size:16px}input.ll{width:90px;font-size:16px}
input[type=time]{font-size:16px}
small{color:#666}
</style></head><body>
<h2>Coop Door Control</h2>

<h3>1. Manual control</h3>
<div class="row"><label><input type="radio" name="m" value="hold" checked> Hold to move</label>
<label><input type="radio" name="m" value="tap"> Tap to run</label></div>
<button class="o" id="bo">OPEN</button>
<button class="c" id="bc">CLOSE</button>
<button class="s" id="bs">STOP</button>

<h3>2. Status</h3>
<div class="box">Motion: <b id="st">-</b><br>Position: <b id="po">-</b><br>
Current: <b id="cu">-</b> A<br>Driver fault: <b id="fa">-</b><br>Last event: <span id="ev">-</span>
<div class="pair"><button class="sm" id="po1">Door is open</button><button class="sm" id="po2">Door is closed</button></div>
<small>Use these to tell the controller where the door is (needed until limit switches are fitted).</small></div>
<div class="row">Speed <input type="range" min="10" max="100" step="5" id="sp"> <b id="spv"></b>%</div>
<div class="row">Open time (up) <input type="range" min="1" max="20" step="0.1" id="tu"> <b id="tuv"></b> s</div>
<div class="row">Close time (down) <input type="range" min="1" max="20" step="0.1" id="td"> <b id="tdv"></b> s</div>
<div class="row"><label><input type="checkbox" id="lk"> Link: open = close +</label>
<input type="number" id="gp" min="0" max="5" step="0.1" inputmode="decimal"> s</div>
<small>Set each to exactly one full open or close. Tap mode and automatic mode both use them. Uncheck the box to set the two times separately.</small>
<div class="row"><label><input type="checkbox" id="sw"> Swap open/close direction</label></div>

<h3>3. Automatic mode</h3>
<div class="auto">
<label style="font-size:19px"><input type="checkbox" id="au"> <b>Run the door automatically</b></label>
<div class="st" id="as">-</div>
Clock: <b id="ck">-</b>
<button class="sm" id="sync">Sync clock from this phone</button>
<div class="row"><label><input type="radio" name="sch" value="0"> Sunrise / sunset</label>
<label><input type="radio" name="sch" value="1"> Fixed times</label></div>
<div id="sunbox">Open <input type="number" id="oo" min="-120" max="240"> min after sunrise<br>
Close <input type="number" id="co" min="-120" max="240"> min after sunset<br>
Lat <input class="ll" id="la"> Long <input class="ll" id="lo"></div>
<div id="fixbox">Open at <input type="time" id="fo"> &nbsp; Close at <input type="time" id="fc"></div>
<div style="margin-top:8px">Today: open <b id="ta">-</b>, close <b id="tc">-</b><span id="sun"></span></div>
<label><input type="checkbox" id="dr"> Dry run (show what it would do, don't move the motor)</label>
<button class="sm" id="demo">Quick demo: open in 1 min, close 2 min later</button>
<small>A manual move pauses automatic mode until the next scheduled change. If the door position is unknown, it waits for you instead of guessing.</small>
</div>

<script>
let keep=null;
const mode=()=>document.querySelector('input[name=m]:checked').value;
function go(d){
  fetch('/move?d='+d+'&mode='+mode());
  if(mode()=='hold'){clearInterval(keep);keep=setInterval(()=>fetch('/keep'),200);}
}
function release(){ if(mode()=='hold'){clearInterval(keep);keep=null;fetch('/stop');} }
for(const [id,d] of [['bo','open'],['bc','close']]){
  const b=document.getElementById(id);
  b.addEventListener('pointerdown',e=>{e.preventDefault();b.setPointerCapture(e.pointerId);go(d);});
  b.addEventListener('pointerup',release);
  b.addEventListener('pointercancel',release);
  b.addEventListener('contextmenu',e=>e.preventDefault());
}
bs.addEventListener('pointerdown',e=>{e.preventDefault();clearInterval(keep);keep=null;fetch('/stop');});
po1.onclick=()=>fetch('/pos?p=open'); po2.onclick=()=>fetch('/pos?p=closed');

function save(){fetch('/settings?speed='+sp.value+'&up='+Math.round(tu.value*1000)+'&down='+Math.round(td.value*1000)
  +'&link='+(lk.checked?1:0)+'&gap='+Math.round(gap()*1000)+'&swap='+(sw.checked?1:0));}
// The gap you type (0 to 5 s), used when the times are linked
const gap=()=>{let g=parseFloat(gp.value);if(isNaN(g))g=0.5;return Math.min(5,Math.max(0,Math.round(g*10)/10));};
const r1=v=>Math.round(v*10)/10;
function showTimes(){tuv.textContent=(+tu.value).toFixed(1);tdv.textContent=(+td.value).toFixed(1);}
// When linked, moving either slider moves the other so open stays longer than close by the gap.
function linkFrom(src){
  if(!lk.checked) return;
  const g=gap();
  if(src==='down'){ if(+td.value>20-g) td.value=r1(20-g); tu.value=r1(+td.value+g); }
  else            { if(+tu.value<1+g)  tu.value=r1(1+g);  td.value=r1(+tu.value-g); }
}
sp.oninput=()=>spv.textContent=sp.value;
tu.oninput=()=>{linkFrom('up');showTimes();};
td.oninput=()=>{linkFrom('down');showTimes();};
lk.onchange=()=>{linkFrom('down');showTimes();save();};
gp.onchange=()=>{gp.value=gap().toFixed(1);linkFrom('down');showTimes();save();};
sp.onchange=save; tu.onchange=save; td.onchange=save; sw.onchange=save;

const hm=m=>String(Math.floor(m/60)).padStart(2,'0')+':'+String(m%60).padStart(2,'0');
const mins=v=>{const p=(v||'0:0').split(':');return (+p[0])*60+(+p[1]);};
const sch=()=>document.querySelector('input[name=sch]:checked').value;
function showSch(){sunbox.style.display=sch()=='0'?'block':'none';fixbox.style.display=sch()=='1'?'block':'none';}
function saveAuto(){
  showSch();
  fetch('/auto?on='+(au.checked?1:0)+'&type='+sch()+'&oo='+oo.value+'&co='+co.value+'&lat='+la.value+'&lon='+lo.value
    +'&fo='+mins(fo.value)+'&fc='+mins(fc.value)+'&dry='+(dr.checked?1:0));
}
for(const el of [au,oo,co,la,lo,fo,fc,dr]) el.onchange=saveAuto;
document.querySelectorAll('input[name=sch]').forEach(r=>r.onchange=saveAuto);
function syncClock(){return fetch('/settime?ms='+Date.now());}
sync.onclick=syncClock;
demo.onclick=async()=>{
  const d=new Date(); const now=d.getHours()*60+d.getMinutes();
  if(now+3>=24*60){alert('Too close to midnight for the demo. Try again after midnight.');return;}
  await syncClock();
  document.querySelector('input[name=sch][value="1"]').checked=true;
  fo.value=hm(now+1); fc.value=hm(now+3); au.checked=true; dr.checked=false; saveAuto();
};

let first=true;
async function poll(){try{const j=await (await fetch('/status')).json();
 st.textContent=j.motion;po.textContent=j.position;cu.textContent=j.amps.toFixed(2);
 fa.textContent=j.fault?'YES':'no';ev.textContent=j.event;
 as.textContent=j.autoStatus; ck.textContent=j.clock;
 ta.textContent=j.openAt; tc.textContent=j.closeAt;
 sun.textContent=(j.type==0&&j.rise)?' (sunrise '+j.rise+', sunset '+j.set+')':'';
 if(first){
  sp.value=j.speed;spv.textContent=j.speed;tu.value=j.up/1000;td.value=j.down/1000;lk.checked=j.link;gp.value=(j.gap/1000).toFixed(1);showTimes();sw.checked=j.swap;
  au.checked=j.auto; dr.checked=j.dry; oo.value=j.oo; co.value=j.co; la.value=j.lat; lo.value=j.lon;
  fo.value=hm(j.fo); fc.value=hm(j.fc);
  document.querySelector('input[name=sch][value="'+j.type+'"]').checked=true; showSch();
  first=false;
 }
}catch(e){ev.textContent='Not connected to the door';}}
syncClock();               // every time the page opens, set the door's clock from the phone
setInterval(poll,500);poll();
</script></body></html>
)HTML";

// ======================= Web handlers =======================

void handleRoot() { server.send_P(200, "text/html", PAGE); }

void handleMove() {
  String d = server.arg("d");
  bool hold = server.arg("mode") != "tap";
  if (d == "open") startMove(OPENING, hold, false);
  else if (d == "close") startMove(CLOSING, hold, false);
  server.send(200, "text/plain", "OK");
}

void handleKeep() { lastKeepAlive = millis(); server.send(200, "text/plain", "OK"); }

void handleStop() {
  fault = false;
  if (moveState != STOPPED) {
    setPos(POS_UNKNOWN);                 // stopped partway
    if (autoOn) overrideOn = true;       // a person stepped in; don't restart until the next scheduled change
  }
  stopMotor("STOP pressed");
  server.send(200, "text/plain", "OK");
}

void handlePos() {
  String p = server.arg("p");
  if (moveState == STOPPED) {
    if (p == "open") { setPos(POS_OPEN); lastEvent = "Position set: OPEN"; }
    else if (p == "closed") { setPos(POS_CLOSED); lastEvent = "Position set: CLOSED"; }
  }
  server.send(200, "text/plain", "OK");
}

void handleSettings() {
  if (server.hasArg("speed")) speedPct = constrain(server.arg("speed").toInt(), 10, 100);
  if (server.hasArg("up"))   travelUpMs = constrain(server.arg("up").toInt(), 1000, (int)HARD_LIMIT_MS);
  if (server.hasArg("down")) travelDownMs = constrain(server.arg("down").toInt(), 1000, (int)HARD_LIMIT_MS);
  if (server.hasArg("link")) linkTimes = server.arg("link") == "1";
  if (server.hasArg("gap"))  linkGapMs = constrain(server.arg("gap").toInt(), 0, 5000);
  applyLink();
  if (server.hasArg("swap")) swapDir = server.arg("swap") == "1";
  prefs.putInt("speed", speedPct);
  prefs.putULong("tup", travelUpMs);
  prefs.putULong("tdn", travelDownMs);
  prefs.putBool("link", linkTimes);
  prefs.putULong("gap", linkGapMs);
  prefs.putBool("swap", swapDir);
  if (moveState != STOPPED) targetPwm = map(speedPct, 0, 100, 0, 255);
  lastEvent = "Settings saved";
  server.send(200, "text/plain", "OK");
}

void handleSetTime() {
  long long ms = atoll(server.arg("ms").c_str());
  if (ms > 1735689600000LL) {             // only accept a sensible time (after 2025)
    struct timeval tv;
    tv.tv_sec = (time_t)(ms / 1000);
    tv.tv_usec = (suseconds_t)((ms % 1000) * 1000);
    settimeofday(&tv, nullptr);
  }
  server.send(200, "text/plain", "OK");
}

void handleAuto() {
  bool wasOn = autoOn;
  if (server.hasArg("on"))   autoOn = server.arg("on") == "1";
  if (server.hasArg("dry"))  dryRun = server.arg("dry") == "1";
  if (server.hasArg("type")) schedType = server.arg("type").toInt() == 1 ? SCHED_FIXED : SCHED_SUN;
  if (server.hasArg("oo"))   openOffsetMin = constrain(server.arg("oo").toInt(), -120, 240);
  if (server.hasArg("co"))   closeOffsetMin = constrain(server.arg("co").toInt(), -120, 240);
  if (server.hasArg("lat"))  latitude = constrain(server.arg("lat").toFloat(), -66.0f, 66.0f);
  if (server.hasArg("lon"))  longitude = constrain(server.arg("lon").toFloat(), -180.0f, 180.0f);
  if (server.hasArg("fo"))   fixedOpenMin = constrain(server.arg("fo").toInt(), 0, 24 * 60 - 1);
  if (server.hasArg("fc"))   fixedCloseMin = constrain(server.arg("fc").toInt(), 0, 24 * 60 - 1);

  prefs.putBool("autoOn", autoOn);
  prefs.putBool("dry", dryRun);
  prefs.putInt("sched", schedType);
  prefs.putInt("oo", openOffsetMin);
  prefs.putInt("co", closeOffsetMin);
  prefs.putFloat("lat", latitude);
  prefs.putFloat("lon", longitude);
  prefs.putInt("fo", fixedOpenMin);
  prefs.putInt("fc", fixedCloseMin);

  // Any settings change starts the schedule fresh: the door is brought to the right state now.
  haveLastDesired = false;
  overrideOn = false;
  lastEvent = autoOn ? (wasOn ? "Automatic settings saved" : "Automatic mode ON") : "Automatic mode OFF";
  lastAutoCheck = 0;
  server.send(200, "text/plain", "OK");
}

void handleStatus() {
  String openAtS = "-", closeAtS = "-", riseS = "", setS = "";
  if (clockValid()) {
    time_t now = time(nullptr), openAt = 0, closeAt = 0, rise, set_;
    int special;
    scheduleNow(now, openAt, closeAt, rise, set_, special);
    if (special == -1) { openAtS = "stays closed"; closeAtS = "(sun doesn't rise)"; }
    else if (special == 1) { openAtS = "stays open"; closeAtS = "(sun doesn't set)"; }
    else {
      openAtS = fmtTime(openAt); closeAtS = fmtTime(closeAt);
      if (schedType == SCHED_SUN) { riseS = fmtTime(rise); setS = fmtTime(set_); }
    }
  }
  String json = "{\"motion\":\"" + String(moveName()) + "\",\"position\":\"" + positionName() +
                "\",\"amps\":" + String(readAmps(), 2) + ",\"fault\":" + (fault ? "true" : "false") +
                ",\"event\":\"" + lastEvent + "\",\"speed\":" + speedPct + ",\"up\":" + travelUpMs + ",\"down\":" + travelDownMs +
                ",\"link\":" + (linkTimes ? "true" : "false") + ",\"gap\":" + linkGapMs +
                ",\"swap\":" + (swapDir ? "true" : "false") +
                ",\"auto\":" + (autoOn ? "true" : "false") + ",\"dry\":" + (dryRun ? "true" : "false") +
                ",\"type\":" + schedType + ",\"oo\":" + openOffsetMin + ",\"co\":" + closeOffsetMin +
                ",\"lat\":" + String(latitude, 4) + ",\"lon\":" + String(longitude, 4) +
                ",\"fo\":" + fixedOpenMin + ",\"fc\":" + fixedCloseMin +
                ",\"clock\":\"" + fmtNow() + "\",\"autoStatus\":\"" + autoStatus +
                "\",\"openAt\":\"" + openAtS + "\",\"closeAt\":\"" + closeAtS +
                "\",\"rise\":\"" + riseS + "\",\"set\":\"" + setS + "\"}";
  server.send(200, "application/json", json);
}

// ======================= Setup and loop =======================

void setup() {
  Serial.begin(115200);
  pinMode(LED_BUILTIN, OUTPUT);               // orange LED kept off
  digitalWrite(LED_BUILTIN, LOW);
  pinMode(PIN_DIR, OUTPUT);
  pinMode(PIN_SLP, OUTPUT);
  pinMode(PIN_FLT, INPUT_PULLUP);
  pinMode(PIN_LIMIT_OPEN, INPUT_PULLUP);
  pinMode(PIN_LIMIT_SHUT, INPUT_PULLUP);
  analogReadResolution(12);
  stopMotor("Ready");                         // start safe: no PWM, driver asleep

  setenv("TZ", TZ_RULE, 1);
  tzset();

  prefs.begin("coopdoor", false);             // settings survive power loss
  speedPct = prefs.getInt("speed", 60);
  // Open/close times. First run after the update: start from the old single
  // "tap run time" for closing; with the times linked, opening is the gap longer.
  unsigned long oldTravel = prefs.getULong("travel", 5000);
  travelDownMs = prefs.getULong("tdn", oldTravel);
  travelUpMs   = prefs.getULong("tup", travelDownMs + 500);
  linkTimes    = prefs.getBool("link", true);
  linkGapMs    = prefs.getULong("gap", 500);
  applyLink();
  swapDir  = prefs.getBool("swap", false);
  doorPos  = (DoorPos)prefs.getUChar("pos", POS_UNKNOWN);
  autoOn   = prefs.getBool("autoOn", false);
  dryRun   = prefs.getBool("dry", false);
  schedType = prefs.getInt("sched", SCHED_SUN);
  openOffsetMin  = prefs.getInt("oo", 15);
  closeOffsetMin = prefs.getInt("co", 30);
  latitude  = prefs.getFloat("lat", 43.21f);
  longitude = prefs.getFloat("lon", -71.54f);
  fixedOpenMin  = prefs.getInt("fo", 7 * 60);
  fixedCloseMin = prefs.getInt("fc", 17 * 60);

  WiFi.softAP(AP_SSID, AP_PASS);
  server.on("/", handleRoot);
  server.on("/move", handleMove);
  server.on("/keep", handleKeep);
  server.on("/stop", handleStop);
  server.on("/pos", handlePos);
  server.on("/settings", handleSettings);
  server.on("/settime", handleSetTime);
  server.on("/auto", handleAuto);
  server.on("/status", handleStatus);
  server.begin();

  ArduinoOTA.setHostname(OTA_NAME);
  ArduinoOTA.onStart([]() {
    if (moveState != STOPPED) setPos(POS_UNKNOWN);
    stopMotor("Wireless upload starting");
  });
  ArduinoOTA.begin();

  Serial.print("Join Wi-Fi \""); Serial.print(AP_SSID);
  Serial.print("\" and open http://"); Serial.println(WiFi.softAPIP());
}

void loop() {
  server.handleClient();
  ArduinoOTA.handle();

  if (moveState != STOPPED) {
    unsigned long ran = millis() - moveStart;
    Move dir = moveState;
    if (digitalRead(PIN_FLT) == LOW) {
      fault = true;
      setPos(POS_UNKNOWN);
      stopMotor("DRIVER FAULT: check wiring, battery voltage, or a jam");
    } else if (dir == OPENING && openLimitPressed()) {
      setPos(POS_OPEN);
      stopMotor("Reached OPEN limit");
    } else if (dir == CLOSING && shutLimitPressed()) {
      setPos(POS_CLOSED);
      stopMotor("Reached CLOSED limit");
    } else if (holdMode && millis() - lastKeepAlive > HOLD_TIMEOUT_MS) {
      setPos(POS_UNKNOWN);
      stopMotor("Button released or Wi-Fi lost");
    } else if (!holdMode && ran > (dir == OPENING ? travelUpMs : travelDownMs)) {
      setPos(dir == OPENING ? POS_OPEN : POS_CLOSED);
      stopMotor(String(autoMove ? "Automatic " : "Tap ") + (dir == OPENING ? "open" : "close") + " finished");
    } else if (ran > HARD_LIMIT_MS) {
      setPos(POS_UNKNOWN);
      stopMotor("20 s safety limit reached");
    }
  }

  // Gentle ramp toward the target speed
  if (millis() - lastRamp >= RAMP_TICK_MS) {
    lastRamp = millis();
    if (currentPwm < targetPwm) currentPwm = min(currentPwm + RAMP_STEP, targetPwm);
    else if (currentPwm > targetPwm) currentPwm = max(currentPwm - RAMP_STEP, targetPwm);
    analogWrite(PIN_PWM, currentPwm);
  }

  // Automatic mode: re-check the schedule every couple of seconds
  if (lastAutoCheck == 0 || millis() - lastAutoCheck >= AUTO_CHECK_MS) {
    lastAutoCheck = millis();
    if (lastAutoCheck == 0) lastAutoCheck = 1;
    autoTick();
  }
}
