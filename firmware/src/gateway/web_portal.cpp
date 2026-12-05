// ============================================================
// Datei:   web_portal.cpp
// Projekt: Briefkastensensor (C++ Portierung von MicroPython)
// Autor:   Jonas Thern
// Hinweis: Kommentare und Formatierung wurden mit Unterstuetzung
//          von kuenstlicher Intelligenz (Claude, Anthropic) erstellt.
// ============================================================

#include "web_portal.h"
#include <WiFi.h>
#include <ESPmDNS.h>
#include <time.h>
#include "esp_attr.h"

static const char* MDNS_HOSTNAME = "briefkastensensor";

// ------------------------------------------------------------
// Klimaverlauf als Ringpuffer im RTC-RAM. RTC_NOINIT_ATTR sorgt
// dafuer, dass der Inhalt Software-Neustarts (WLAN-Ausfall,
// Konfigurationsaenderung, Watchdog) uebersteht. Nach einem
// Stromausfall ist der Speicher undefiniert, die Magic-Zahl und
// die Grenzpruefung erkennen das und leeren den Puffer.
// ------------------------------------------------------------
// Nur bei Aenderung des Datenformats (ClimateSample/ClimateLog)
// erhoehen, damit inkompatible alte Werte verworfen werden.
static const uint32_t CLIMATE_LOG_MAGIC = 0xC11A7E01;

struct ClimateLog {
    uint32_t      magic;
    uint16_t      head;   // naechste Schreibposition
    uint16_t      count;  // Anzahl gueltiger Eintraege
    ClimateSample samples[CLIMATE_LOG_LEN];
};

RTC_NOINIT_ATTR static ClimateLog climate_log;

static void climateLogValidate() {
    if (climate_log.magic != CLIMATE_LOG_MAGIC ||
        climate_log.head >= CLIMATE_LOG_LEN ||
        climate_log.count > CLIMATE_LOG_LEN) {
        memset(&climate_log, 0, sizeof(climate_log));
        climate_log.magic = CLIMATE_LOG_MAGIC;
        Serial.println("Klimaverlauf: neuer leerer Puffer angelegt");
    } else {
        Serial.print("Klimaverlauf: ");
        Serial.print(climate_log.count);
        Serial.println(" Werte aus dem RTC-RAM uebernommen");
    }
}

// Systemzeit nur nutzen, wenn NTP bereits eine plausible Zeit geliefert hat
static bool clockValid(time_t& now) {
    now = time(nullptr);
    return now > 1700000000;
}

// ------------------------------------------------------------
// HTML-Oberflaeche: eine Seite, Status per JSON alle 5 Sekunden.
// Umlaute als HTML-Entities, damit der Quelltext reines ASCII bleibt.
// ------------------------------------------------------------
static const char PAGE_HTML[] PROGMEM = R"HTML(<!DOCTYPE html>
<html lang="de">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>Briefkastensensor</title>
<style>
 body{font-family:sans-serif;max-width:520px;margin:20px auto;padding:0 12px;background:#f4f4f4;color:#222}
 h1{font-size:1.3em}h2{font-size:1.05em;margin-top:24px}
 .card{background:#fff;border-radius:8px;padding:14px;margin-bottom:12px;box-shadow:0 1px 3px rgba(0,0,0,.15)}
 .row{display:flex;justify-content:space-between;padding:3px 0}
 .val{font-weight:bold}
 .ok{color:#1a7f37}.warn{color:#b35c00}.err{color:#c00}
 button{background:#2b6cb0;color:#fff;border:none;border-radius:6px;padding:9px 14px;font-size:1em;cursor:pointer}
 button:disabled{background:#999}
 input{width:100%;box-sizing:border-box;padding:7px;margin:3px 0 10px;border:1px solid #bbb;border-radius:5px}
 label{font-size:.9em;color:#555}
 .note{font-size:.8em;color:#777}
 .chart{width:100%;height:auto;display:block;margin:2px 0 10px}
 .log{width:100%;border-collapse:collapse;font-size:.85em;margin:8px 0 12px}
 .log td,.log th{border-bottom:1px solid #eee;padding:4px 3px;text-align:left;vertical-align:top}
 .chart text{font-size:11px;fill:#777}
</style>
</head>
<body>
<h1>Briefkastensensor Gateway</h1>

<div class="card">
 <h2 style="margin-top:0">Sendemodul</h2>
 <div class="row"><span>Briefkasten</span><span class="val" id="mail">-</span></div>
 <div class="row"><span>Akku-Warnflag</span><span class="val" id="batt">-</span></div>
 <div class="row"><span>Akkuspannung</span><span class="val" id="volt">-</span></div>
 <div class="row"><span>Distanz</span><span class="val" id="dist">-</span></div>
 <div class="row"><span>Letzter Kontakt</span><span class="val" id="seen">-</span></div>
 <button id="btnReset" onclick="doReset()">Sender-Flags zur&uuml;cksetzen</button>
 <p class="note">Der Befehl wird im n&auml;chsten Empfangsfenster des Senders
 zugestellt (Sender meldet sich alle zwei Stunden).</p>
</div>

<div class="card">
 <h2 style="margin-top:0">Gateway</h2>
 <div class="row"><span>Temperatur</span><span class="val" id="temp">-</span></div>
 <div class="row"><span>Luftfeuchte</span><span class="val" id="hum">-</span></div>
 <div class="row"><span>Status</span><span class="val" id="status">-</span></div>
</div>

<div class="card">
 <h2 style="margin-top:0">Verlauf (24 h)</h2>
 <div class="row"><span>Temperatur</span><span class="note" id="tRange"></span></div>
 <svg id="chT" class="chart" viewBox="0 0 500 170"></svg>
 <div class="row"><span>Luftfeuchte</span><span class="note" id="hRange"></span></div>
 <svg id="chH" class="chart" viewBox="0 0 500 170"></svg>
 <p class="note">Ein Messwert alle 5 Minuten. Der Verlauf &uuml;bersteht
 Neustarts des Gateways, nicht aber einen Stromausfall.</p>
</div>

<div class="card">
 <h2 style="margin-top:0">E-Mail-Versand</h2>
 <div class="row"><span>Letzter Versand</span><span class="val" id="mlState">-</span></div>
 <div class="row"><span>Betreff</span><span id="mlSubj">-</span></div>
 <div class="row"><span>Zeitpunkt</span><span id="mlTime">-</span></div>
 <table class="log" id="mlTable"></table>
 <label><input type="checkbox" id="testAll" style="width:auto;margin-right:6px">an alle Empf&auml;nger (sonst nur an das SMTP-Konto)</label><br>
 <button id="btnTest" onclick="doTest()">Testmail senden</button>
 <p class="note">Der Versand blockiert das Gateway f&uuml;r einige Sekunden.
 Eine in dieser Zeit eintreffende Meldung des Senders wird durch den
 Handshake im n&auml;chsten Zyklus wiederholt.</p>
</div>

<div class="card">
 <h2 style="margin-top:0">Konfiguration</h2>
 <form onsubmit="saveConfig(event)">
  <label>WLAN SSID</label>
  <input name="wifi_ssid" id="wifi_ssid">
  <label>WLAN Passwort (leer = unver&auml;ndert)</label>
  <input name="wifi_pass" type="password" autocomplete="new-password">
  <label>SMTP Benutzer</label>
  <input name="smtp_user" id="smtp_user">
  <label>SMTP Passwort (leer = unver&auml;ndert)</label>
  <input name="smtp_pass" type="password" autocomplete="new-password">
  <label>Empf&auml;nger (kommagetrennt)</label>
  <input name="recipients" id="recipients">
  <button type="submit">Speichern und Neustart</button>
  <p class="note">Der AES-Schl&uuml;ssel ist aus Sicherheitsgr&uuml;nden nur
  &uuml;ber die .env Provisionierung &auml;nderbar.</p>
 </form>
</div>

<script>
function fmtSeen(s){
 if(s<0)return "noch kein Kontakt";
 if(s<120)return s+" s";
 if(s<7200)return Math.round(s/60)+" min";
 return (s/3600).toFixed(1)+" h";
}
async function poll(){
 try{
  const r=await fetch('/api/status');
  const d=await r.json();
  const mail=document.getElementById('mail');
  mail.textContent=d.valid?(d.mail?"POST EINGEWORFEN":"leer"):"-";
  mail.className="val "+(d.mail?"warn":"ok");
  const batt=document.getElementById('batt');
  batt.textContent=d.valid?(d.batt?"AKKU NIEDRIG":"in Ordnung"):"-";
  batt.className="val "+(d.batt?"err":"ok");
  document.getElementById('volt').textContent=d.valid?d.voltage.toFixed(2)+" V":"-";
  document.getElementById('dist').textContent=d.valid?d.distance+" mm":"-";
  document.getElementById('seen').textContent=fmtSeen(d.last_seen_s);
  document.getElementById('temp').textContent=d.climate_ok?d.temp.toFixed(1)+" \u00B0C":"-";
  document.getElementById('hum').textContent=d.climate_ok?d.hum.toFixed(1)+" %":"-";
  document.getElementById('status').textContent=d.status;
  const b=document.getElementById('btnReset');
  b.disabled=d.reset_pending;
  b.textContent=d.reset_pending?"Reset wartet auf Sender...":"Sender-Flags zur\u00FCcksetzen";
 }catch(e){}
}
async function doReset(){
 await fetch('/api/reset',{method:'POST'});
 poll();
}
async function saveConfig(ev){
 ev.preventDefault();
 const fd=new FormData(ev.target);
 const r=await fetch('/api/config',{method:'POST',body:new URLSearchParams(fd)});
 alert(await r.text());
}
async function loadConfig(){
 try{
  const r=await fetch('/api/config');
  const d=await r.json();
  document.getElementById('wifi_ssid').value=d.wifi_ssid;
  document.getElementById('smtp_user').value=d.smtp_user;
  document.getElementById('recipients').value=d.recipients;
 }catch(e){}
}
// Liniendiagramm als SVG: d = [[ms,wert],...], x-Achse letzte 24 h
function drawChart(id,d,color,unit){
 const svg=document.getElementById(id);
 const W=500,H=170,L=38,R=8,T=8,B=22;
 const now=Date.now(),x0=now-864e5;
 let s='';
 if(d.length<2){
  svg.innerHTML='<text x="250" y="85" text-anchor="middle">noch zu wenig Messwerte</text>';
  return;
 }
 let lo=Math.min(...d.map(p=>p[1])),hi=Math.max(...d.map(p=>p[1]));
 const span=Math.max(hi-lo,2);
 const step=[0.5,1,2,5,10,20].find(v=>span/v<=5)||20;
 lo=Math.floor((lo-span*.05)/step)*step;hi=Math.ceil((hi+span*.05)/step)*step;
 const X=t=>L+(t-x0)/864e5*(W-L-R);
 const Y=v=>T+(hi-v)/(hi-lo)*(H-T-B);
 for(let v=lo;v<=hi+1e-9;v+=step){
  s+='<line x1="'+L+'" x2="'+(W-R)+'" y1="'+Y(v)+'" y2="'+Y(v)+'" stroke="#e3e3e3"/>';
  s+='<text x="'+(L-4)+'" y="'+(Y(v)+4)+'" text-anchor="end">'+(+v.toFixed(1))+'</text>';
 }
 // Stundenmarken alle 3 Stunden zur vollen Stunde (Ortszeit des Browsers)
 const h=new Date(x0);h.setMinutes(0,0,0);
 for(let t=h.getTime()+36e5;t<now;t+=36e5){
  const hr=new Date(t).getHours();
  if(hr%3)continue;
  s+='<line x1="'+X(t)+'" x2="'+X(t)+'" y1="'+T+'" y2="'+(H-B)+'" stroke="#eee"/>';
  s+='<text x="'+X(t)+'" y="'+(H-6)+'" text-anchor="middle">'+hr+':00</text>';
 }
 // Linie, bei Luecken ueber 15 min neu ansetzen (Gateway war aus)
 let path='',prev=null;
 for(const p of d){
  if(p[0]<x0)continue;
  path+=(prev===null||p[0]-prev>9e5?'M':'L')+X(p[0]).toFixed(1)+' '+Y(p[1]).toFixed(1);
  prev=p[0];
 }
 s+='<path d="'+path+'" fill="none" stroke="'+color+'" stroke-width="2" stroke-linejoin="round"/>';
 svg.innerHTML=s;
}
function rangeText(d,unit){
 if(!d.length)return "";
 const v=d.map(p=>p[1]);
 return "min "+Math.min(...v).toFixed(1)+" / max "+Math.max(...v).toFixed(1)+" "+unit;
}
async function loadHistory(){
 try{
  const r=await fetch('/api/history');
  const j=await r.json();
  // Zeitbasis des Gateways auf die Browseruhr umrechnen
  const off=Date.now()-j.now*1000;
  const t=j.s.map(e=>[e[0]*1000+off,e[1]/10]);
  const h=j.s.map(e=>[e[0]*1000+off,e[2]/10]);
  drawChart('chT',t,'#c0392b');
  drawChart('chH',h,'#2b6cb0');
  document.getElementById('tRange').textContent=rangeText(t,"\u00B0C");
  document.getElementById('hRange').textContent=rangeText(h,"%");
 }catch(e){}
}
function esc(t){return String(t).replace(/[&<>]/g,c=>({'&':'&amp;','<':'&lt;','>':'&gt;'}[c]));}
function fmtTs(ts,off){
 if(!ts)return "ohne Uhrzeit";
 return new Date(ts*1000+off).toLocaleString('de-DE');
}
async function loadMailLog(){
 try{
  const r=await fetch('/api/maillog');
  const d=await r.json();
  const off=d.now?Date.now()-d.now*1000:0;
  const bt=document.getElementById('btnTest');
  bt.disabled=d.test_pending;
  bt.textContent=d.test_pending?"Testmail wird gesendet...":"Testmail senden";
  const st=document.getElementById('mlState');
  if(!d.valid){st.textContent="noch kein Versand";st.className="val";
   document.getElementById('mlTable').innerHTML="";return;}
  st.textContent=(d.ok?"erfolgreich":"FEHLGESCHLAGEN")+" ("+d.source+")";
  st.className="val "+(d.ok?"ok":"err");
  document.getElementById('mlSubj').textContent=d.subject+" an "+d.recipients+" Empf.";
  document.getElementById('mlTime').textContent=fmtTs(d.ts,off);
  let h='<tr><th>#</th><th>Uhrzeit</th><th>Dauer</th><th>Ergebnis</th></tr>';
  for(const a of d.attempts){
   h+='<tr><td>'+a.nr+'</td><td>'+(a.ts?new Date(a.ts*1000+off).toLocaleTimeString('de-DE'):'-')+
      '</td><td>'+(a.dur_ms/1000).toFixed(1)+' s</td><td class="'+(a.ok?'ok':'err')+'">'+
      (a.ok?'OK':esc(a.err))+'</td></tr>';
  }
  document.getElementById('mlTable').innerHTML=h;
 }catch(e){}
}
async function doTest(){
 const all=document.getElementById('testAll').checked;
 if(all&&!confirm("Testmail wirklich an alle Empf\u00E4nger senden?"))return;
 const r=await fetch('/api/testmail',{method:'POST',body:new URLSearchParams({all:all?1:0})});
 if(!r.ok)alert(await r.text());
 loadMailLog();
}
poll();loadConfig();loadHistory();loadMailLog();
setInterval(poll,5000);setInterval(loadHistory,60000);setInterval(loadMailLog,5000);
</script>
</body>
</html>)HTML";

// ------------------------------------------------------------
// Hilfsfunktion: String JSON-sicher maskieren
// ------------------------------------------------------------
static String jsonEscape(const String& in) {
    String out;
    out.reserve(in.length() + 4);
    for (size_t i = 0; i < in.length(); i++) {
        char c = in.charAt(i);
        if (c == '"' || c == '\\') { out += '\\'; out += c; }
        else if (c == '\n' || c == '\r') { out += ' '; }
        else out += c;
    }
    return out;
}

bool WebPortal::begin(NvsConfig* cfg, const String& password) {
    cfg_  = cfg;
    pass_ = password;

    if (pass_.length() == 0) {
        Serial.println("Warnung: Portal ohne Passwortschutz, PORTAL_PASS in .env setzen");
    }

    server_.on("/", HTTP_GET, [this]() { handleRoot(); });
    server_.on("/api/status", HTTP_GET, [this]() { handleApiStatus(); });
    server_.on("/api/reset",  HTTP_POST, [this]() { handleApiReset(); });
    server_.on("/api/config", HTTP_GET,  [this]() { handleApiConfig(); });
    server_.on("/api/config", HTTP_POST, [this]() { handleApiConfig(); });
    server_.on("/api/history", HTTP_GET, [this]() { handleApiHistory(); });
    server_.on("/api/maillog", HTTP_GET, [this]() { handleApiMailLog(); });
    server_.on("/api/testmail", HTTP_POST, [this]() { handleApiTestMail(); });
    server_.onNotFound([this]() { server_.send(404, "text/plain", "Nicht gefunden"); });
    server_.begin();

    climateLogValidate();

    // mDNS: Portal unter http://briefkastensensor.local/ erreichbar
    if (MDNS.begin(MDNS_HOSTNAME)) {
        MDNS.addService("http", "tcp", 80);
        Serial.print("Portal erreichbar unter http://");
        Serial.print(MDNS_HOSTNAME);
        Serial.print(".local/ oder http://");
        Serial.println(WiFi.localIP());
    } else {
        Serial.print("mDNS nicht verfuegbar, Portal unter http://");
        Serial.println(WiFi.localIP());
    }
    return true;
}

void WebPortal::handle() {
    server_.handleClient();
    sampleClimate();

    // Verzoegerten Neustart nach Konfigurationsaenderung ausfuehren
    if (restart_at_ms_ != 0 && millis() > restart_at_ms_) {
        Serial.println("Neustart nach Konfigurationsaenderung");
        delay(100);
        ESP.restart();
    }
}

// ------------------------------------------------------------
// Klimawert in den Ringpuffer schreiben, sobald seit dem letzten
// Eintrag das Messintervall verstrichen ist. Ohne gueltige NTP-Zeit
// wird nicht aufgezeichnet, da sonst keine Zeitachse moeglich ist.
// ------------------------------------------------------------
void WebPortal::sampleClimate() {
    static uint32_t last_check_ms = 0;
    if (millis() - last_check_ms < 1000) return;
    last_check_ms = millis();

    time_t now;
    if (!climate_ || !clockValid(now)) return;

    if (climate_log.count > 0) {
        uint16_t last = (climate_log.head + CLIMATE_LOG_LEN - 1) % CLIMATE_LOG_LEN;
        uint32_t last_ts = climate_log.samples[last].ts;
        // Uhr zurueckgesprungen (z. B. falscher NTP-Wert): Puffer verwerfen
        if ((uint32_t)now < last_ts) {
            climate_log.head = 0;
            climate_log.count = 0;
        } else if ((uint32_t)now - last_ts < CLIMATE_LOG_INTERVAL_S) {
            return;
        }
    }

    float temp, hum;
    if (!climate_(temp, hum) || isnan(temp) || isnan(hum)) return;

    ClimateSample& s = climate_log.samples[climate_log.head];
    s.ts     = (uint32_t)now;
    s.temp10 = (int16_t)lroundf(temp * 10.0f);
    s.hum10  = (uint16_t)lroundf(constrain(hum, 0.0f, 100.0f) * 10.0f);
    climate_log.head = (climate_log.head + 1) % CLIMATE_LOG_LEN;
    if (climate_log.count < CLIMATE_LOG_LEN) climate_log.count++;
}

void WebPortal::updateRemote(uint8_t mail, uint8_t batt, float voltage, uint16_t distance) {
    remote_.valid        = true;
    remote_.mail_flag    = mail;
    remote_.batt_flag    = batt;
    remote_.voltage      = voltage;
    remote_.distance     = distance;
    remote_.last_seen_ms = millis();
}

// ------------------------------------------------------------
// HTTP Basic Auth, sofern ein Portal-Passwort hinterlegt ist
// ------------------------------------------------------------
bool WebPortal::requireAuth() {
    if (pass_.length() == 0) return true;
    if (!server_.authenticate("admin", pass_.c_str())) {
        server_.requestAuthentication();
        return false;
    }
    return true;
}

void WebPortal::handleRoot() {
    if (!requireAuth()) return;
    server_.send_P(200, "text/html", PAGE_HTML);
}

void WebPortal::handleApiStatus() {
    if (!requireAuth()) return;

    // Letzter Kontakt in Sekunden, -1 wenn noch nie
    long seen_s = -1;
    if (remote_.valid) {
        seen_s = (long)((millis() - remote_.last_seen_ms) / 1000UL);
    }

    float temp = 0, hum = 0;
    bool climate_ok = climate_ ? climate_(temp, hum) : false;

    String json = "{";
    json += "\"valid\":" + String(remote_.valid ? "true" : "false");
    json += ",\"mail\":" + String(remote_.mail_flag);
    json += ",\"batt\":" + String(remote_.batt_flag);
    json += ",\"voltage\":" + String(remote_.voltage, 2);
    json += ",\"distance\":" + String(remote_.distance);
    json += ",\"last_seen_s\":" + String(seen_s);
    json += ",\"reset_pending\":" + String(reset_pending_ ? "true" : "false");
    json += ",\"climate_ok\":" + String(climate_ok ? "true" : "false");
    json += ",\"temp\":" + String(temp, 1);
    json += ",\"hum\":" + String(hum, 1);
    json += ",\"status\":\"" + jsonEscape(status_text_ ? *status_text_ : String("")) + "\"";
    json += "}";
    server_.send(200, "application/json", json);
}

// ------------------------------------------------------------
// Klimaverlauf als JSON: {"now":UNIX,"s":[[ts,temp10,hum10],...]}
// aeltester Wert zuerst, nur Eintraege der letzten 24 Stunden
// ------------------------------------------------------------
void WebPortal::handleApiHistory() {
    if (!requireAuth()) return;

    time_t now;
    bool valid = clockValid(now);

    String json;
    json.reserve(32 + climate_log.count * 24);
    json = "{\"now\":" + String(valid ? (uint32_t)now : 0) + ",\"s\":[";
    bool first = true;
    if (valid) {
        uint16_t start = (climate_log.head + CLIMATE_LOG_LEN - climate_log.count) % CLIMATE_LOG_LEN;
        for (uint16_t i = 0; i < climate_log.count; i++) {
            const ClimateSample& s = climate_log.samples[(start + i) % CLIMATE_LOG_LEN];
            if ((uint32_t)now - s.ts > 86400UL) continue;
            if (!first) json += ',';
            first = false;
            json += '[';
            json += String(s.ts);
            json += ',';
            json += String(s.temp10);
            json += ',';
            json += String(s.hum10);
            json += ']';
        }
    }
    json += "]}";
    server_.send(200, "application/json", json);
}

// ------------------------------------------------------------
// Protokoll des letzten Versandzyklus als JSON
// ------------------------------------------------------------
void WebPortal::handleApiMailLog() {
    if (!requireAuth()) return;

    time_t now;
    bool clock_ok = clockValid(now);

    String json = "{\"now\":" + String(clock_ok ? (uint32_t)now : 0);
    json += ",\"test_pending\":" + String(test_pending_ ? "true" : "false");

    if (!mailer_ || !mailer_->lastLog().valid) {
        json += ",\"valid\":false}";
        server_.send(200, "application/json", json);
        return;
    }

    const MailLog& log = mailer_->lastLog();
    json += ",\"valid\":true";
    json += ",\"ok\":" + String(log.ok ? "true" : "false");
    json += ",\"ts\":" + String(log.ts);
    json += ",\"recipients\":" + String(log.recipients);
    json += ",\"subject\":\"" + jsonEscape(log.subject) + "\"";
    json += ",\"source\":\"" + jsonEscape(log.source) + "\"";
    json += ",\"attempts\":[";
    for (size_t i = 0; i < log.attempts.size(); i++) {
        const MailAttempt& a = log.attempts[i];
        if (i > 0) json += ',';
        json += "{\"nr\":" + String(a.nr);
        json += ",\"ts\":" + String(a.ts);
        json += ",\"dur_ms\":" + String(a.dur_ms);
        json += ",\"ok\":" + String(a.ok ? "true" : "false");
        json += ",\"err\":\"" + jsonEscape(a.err) + "\"}";
    }
    json += "]}";
    server_.send(200, "application/json", json);
}

// ------------------------------------------------------------
// Testmail anfordern. Der Versand selbst laeuft in der Hauptschleife.
// ------------------------------------------------------------
void WebPortal::handleApiTestMail() {
    if (!requireAuth()) return;
    if (test_pending_) {
        server_.send(409, "text/plain", "Es wird bereits eine Testmail gesendet.");
        return;
    }
    test_to_all_  = server_.hasArg("all") && server_.arg("all") == "1";
    test_pending_ = true;
    Serial.println(test_to_all_ ? "Portal: Testmail an alle Empfaenger angefordert"
                                : "Portal: Testmail an SMTP-Konto angefordert");
    server_.send(200, "text/plain", "Testmail vorgemerkt");
}

void WebPortal::handleApiReset() {
    if (!requireAuth()) return;
    reset_pending_ = true;
    Serial.println("Portal: Flag-Reset vorgemerkt");
    server_.send(200, "text/plain", "Reset vorgemerkt");
}

void WebPortal::handleApiConfig() {
    if (!requireAuth()) return;

    if (server_.method() == HTTP_GET) {
        // Nur unkritische Werte ausliefern, Passwoerter niemals anzeigen
        String json = "{";
        json += "\"wifi_ssid\":\"" + jsonEscape(cfg_->readString("wifi_ssid")) + "\"";
        json += ",\"smtp_user\":\"" + jsonEscape(cfg_->readString("smtp_user")) + "\"";
        json += ",\"recipients\":\"" + jsonEscape(cfg_->readString("recipients")) + "\"";
        json += "}";
        server_.send(200, "application/json", json);
        return;
    }

    // POST: Werte uebernehmen, leere Passwortfelder lassen den
    // gespeicherten Wert unveraendert
    bool changed = false;
    const char* keys[] = {"wifi_ssid", "smtp_user", "recipients"};
    for (const char* key : keys) {
        if (server_.hasArg(key)) {
            String val = server_.arg(key);
            val.trim();
            if (val.length() > 0 && val != cfg_->readString(key)) {
                changed |= cfg_->writeString(key, val);
            }
        }
    }
    const char* secrets[] = {"wifi_pass", "smtp_pass"};
    for (const char* key : secrets) {
        if (server_.hasArg(key)) {
            String val = server_.arg(key);
            if (val.length() > 0) {
                changed |= cfg_->writeString(key, val);
            }
        }
    }

    if (changed) {
        server_.send(200, "text/plain",
                     "Gespeichert. Das Gateway startet in wenigen Sekunden neu.");
        restart_at_ms_ = millis() + 2000;
    } else {
        server_.send(200, "text/plain", "Keine Aenderungen erkannt.");
    }
}
