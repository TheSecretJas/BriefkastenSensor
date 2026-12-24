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
#include <Update.h>
#include "esp_task_wdt.h"
#include <Preferences.h>
#include "esp_system.h"

static const char* MDNS_HOSTNAME = "briefkastensensor";

// ------------------------------------------------------------
// Firmware-Kennung: steht als Klartext in jeder Gateway-Firmware.
// Beim Upload wird die Datei danach durchsucht, damit nicht
// versehentlich die Sender- oder Provisionierungs-Firmware auf
// das Gateway gespielt wird (beide sind gueltige ESP32-Images).
// ------------------------------------------------------------
// Die Kennung wird zusaetzlich in /api/status ausgegeben. Das stellt
// sicher, dass der Text am Stueck im Image steht und nicht durch
// Compiler-Optimierung des Vergleichs entfaellt. Die CI prueft das.
static const char FW_ID[] = "BKS-FW-ID:gateway";
static const size_t FW_ID_LEN = sizeof(FW_ID) - 1;

// Build-Zeitpunkt als einfache Versionskennung im Portal
static const char FW_BUILD[] = __DATE__ " " __TIME__;

// Grund des letzten Neustarts, fuer die Fehlersuche im Portal
static const char* resetReasonText() {
    switch (esp_reset_reason()) {
        case ESP_RST_POWERON:  return "Einschalten";
        case ESP_RST_SW:       return "Software (Update, Konfiguration, WLAN)";
        case ESP_RST_PANIC:    return "Absturz";
        case ESP_RST_INT_WDT:
        case ESP_RST_TASK_WDT:
        case ESP_RST_WDT:      return "Watchdog";
        case ESP_RST_BROWNOUT: return "Unterspannung";
        case ESP_RST_EXT:      return "Reset-Taste";
        default:               return "unbekannt";
    }
}

// Systemzeit nur nutzen, wenn NTP bereits eine plausible Zeit geliefert hat
static bool clockValid(time_t& now) {
    now = time(nullptr);
    return now > 1700000000;
}

// ------------------------------------------------------------
// HTML-Oberflaeche: eine Seite mit drei Reitern (Uebersicht, Verlauf,
// System), Status per JSON alle 5 Sekunden.
// Umlaute als HTML-Entities, damit der Quelltext reines ASCII bleibt.
// ------------------------------------------------------------
static const char PAGE_HTML[] PROGMEM = R"HTML(<!DOCTYPE html>
<html lang="de">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>Briefkastensensor</title>
<style>
 body{font-family:sans-serif;max-width:560px;margin:16px auto;padding:0 12px;background:#f4f4f4;color:#222}
 h1{font-size:1.25em;margin:4px 0 12px}h2{font-size:1.05em;margin:0 0 8px}
 .tabs{display:flex;gap:6px;margin-bottom:12px}
 .tabs button{flex:1;background:#dfe5ec;color:#2b4a6b;font-weight:bold}
 .tabs button.on{background:#2b6cb0;color:#fff}
 .card{background:#fff;border-radius:8px;padding:14px;margin-bottom:12px;box-shadow:0 1px 3px rgba(0,0,0,.15)}
 .row{display:flex;justify-content:space-between;padding:3px 0}
 .val{font-weight:bold}
 .big{display:flex;gap:10px;margin-bottom:8px}
 .big div{flex:1;background:#f6f8fa;border-radius:6px;padding:8px;text-align:center}
 .big b{display:block;font-size:1.4em;margin-top:2px}
 .big span{font-size:.8em;color:#666}
 .ok{color:#1a7f37}.warn{color:#b35c00}.err{color:#c00}
 button{background:#2b6cb0;color:#fff;border:none;border-radius:6px;padding:9px 14px;font-size:1em;cursor:pointer}
 button:disabled{background:#999}
 input{width:100%;box-sizing:border-box;padding:7px;margin:3px 0 10px;border:1px solid #bbb;border-radius:5px}
 label{font-size:.9em;color:#555}
 .pair{display:flex;gap:10px}.pair>div{flex:1}
 .note{font-size:.8em;color:#777}
 .hint{font-size:.85em;color:#c00}
 .chart{width:100%;height:auto;display:block;margin:2px 0 8px}
 .chart text{font-size:11px;fill:#777}
 .lg{font-size:.85em;color:#555;margin:6px 0 2px}
 .lg i{display:inline-block;width:12px;height:3px;vertical-align:middle;margin:0 4px 0 10px}
 .log{width:100%;border-collapse:collapse;font-size:.85em;margin:8px 0 12px}
 .log td,.log th{border-bottom:1px solid #eee;padding:4px 3px;text-align:left;vertical-align:top}
 .log td.n,.log th.n{text-align:right}
 .pane{display:none}.pane.on{display:block}
</style>
</head>
<body>
<h1>Briefkastensensor</h1>
<div class="tabs">
 <button id="t-uebersicht" onclick="tab('uebersicht')">&Uuml;bersicht</button>
 <button id="t-verlauf" onclick="tab('verlauf')">Verlauf</button>
 <button id="t-system" onclick="tab('system')">System</button>
</div>

<!-- ===================== Uebersicht ===================== -->
<div class="pane" id="p-uebersicht">
<div class="card">
 <h2>Briefkasten</h2>
 <div class="big">
  <div><span>Post</span><b id="mail">-</b></div>
  <div><span>Akku</span><b id="batt">-</b></div>
 </div>
 <div class="row"><span>Akkuspannung</span><span class="val" id="volt">-</span></div>
 <div class="row"><span>Distanz</span><span class="val" id="dist">-</span></div>
 <div class="row"><span>Letzter Kontakt</span><span class="val" id="seen">-</span></div>
 <button id="btnReset" onclick="doReset()" style="margin-top:8px">Sender-Flags zur&uuml;cksetzen</button>
 <p class="note">Der Befehl wird beim n&auml;chsten Kontakt des Senders
 zugestellt (alle zwei Stunden).</p>
</div>

<div class="card">
 <h2>Raumklima</h2>
 <div class="big">
  <div><span>Temperatur</span><b id="temp">-</b></div>
  <div><span>Luftfeuchte</span><b id="hum">-</b></div>
 </div>
 <div class="row"><span>Temperatur 24 h</span><span class="note" id="tRange"></span></div>
 <svg id="chT" class="chart" viewBox="0 0 500 160"></svg>
 <div class="row"><span>Luftfeuchte 24 h</span><span class="note" id="hRange"></span></div>
 <svg id="chH" class="chart" viewBox="0 0 500 160"></svg>
</div>
</div>

<!-- ===================== Verlauf ===================== -->
<div class="pane" id="p-verlauf">
<div class="card">
 <h2>Innen und au&szlig;en (24 h)</h2>
 <div class="big">
  <div><span>Innen</span><b id="vIn">-</b></div>
  <div><span>Au&szlig;en</span><b id="vOut">-</b></div>
  <div><span>Differenz</span><b id="vDiff">-</b></div>
 </div>
 <p class="hint" id="geoHint"></p>
 <div class="lg"><i style="background:#c0392b"></i>Innen<i style="background:#2b6cb0"></i>Au&szlig;en</div>
 <svg id="chIO" class="chart" viewBox="0 0 500 170"></svg>
 <div class="lg"><i style="background:#7d3c98"></i>Differenz innen &minus; au&szlig;en</div>
 <svg id="chD" class="chart" viewBox="0 0 500 140"></svg>
</div>

<div class="card">
 <h2>Akku Sender</h2>
 <div class="big">
  <div><span>Aktuell</span><b id="bNow">-</b></div>
  <div><span>Trend (7 Tage)</span><b id="bTrend">-</b></div>
  <div><span>Warnung unter</span><b id="bWarn">-</b></div>
 </div>
 <div class="lg"><i style="background:#d68910"></i>Spannung, letzte 7 Tage<i style="background:#c0392b"></i>Warnschwelle</div>
 <svg id="chB" class="chart" viewBox="0 0 500 160"></svg>
 <div class="lg"><i style="background:#d68910"></i>&Oslash; pro Tag<i style="background:#f0c27b"></i>Minimum / Maximum</div>
 <svg id="chBDays" class="chart" viewBox="0 0 500 160"></svg>
 <p class="note">Ein Messwert pro Kontakt des Senders (alle zwei Stunden),
 bis zu 30 Tage. Der Verlauf liegt im RAM des Gateways und &uuml;bersteht
 Neustarts und Firmware-Updates, nicht aber einen Stromausfall. Die
 Spannung schwankt mit der Temperatur; aussagekr&auml;ftig ist der Trend
 &uuml;ber mehrere Tage.</p>
</div>

<div class="card">
 <h2>Langzeit (Tageswerte)</h2>
 <div class="lg"><i style="background:#c0392b"></i>&Oslash; innen<i style="background:#2b6cb0"></i>&Oslash; au&szlig;en</div>
 <svg id="chDays" class="chart" viewBox="0 0 500 170"></svg>
 <div class="lg">Heizgradstunden pro Monat</div>
 <svg id="chKh" class="chart" viewBox="0 0 500 150"></svg>
 <table class="log" id="monTable"></table>
 <p class="note">Heizgradstunden = Summe der Differenz innen minus au&szlig;en
 &uuml;ber die Zeit (Kelvinstunden). Sie sind ungef&auml;hr proportional zum
 W&auml;rmeverlust und machen kalte und milde Monate vergleichbar. &bdquo;Abdeckung&ldquo;
 zeigt, wie viel des Monats aufgezeichnet wurde; L&uuml;cken senken die Summe.
 Tageswerte werden um Mitternacht gespeichert und &uuml;berstehen Stromausf&auml;lle.</p>
 <p class="note">Au&szlig;entemperatur: <a href="https://open-meteo.com/">Open-Meteo.com</a> (CC BY 4.0)</p>
</div>
</div>

<!-- ===================== System ===================== -->
<div class="pane" id="p-system">
<div class="card">
 <h2>E-Mail-Versand</h2>
 <div class="row"><span>Letzter Versand</span><span class="val" id="mlState">-</span></div>
 <div class="row"><span>Betreff</span><span id="mlSubj">-</span></div>
 <div class="row"><span>Zeitpunkt</span><span id="mlTime">-</span></div>
 <table class="log" id="mlTable"></table>
 <p class="hint" id="mlHint"></p>
 <button id="btnTest" onclick="doTest()">Testmail senden</button>
 <p class="note">Der Versand blockiert das Gateway f&uuml;r einige Sekunden.
 Eine in dieser Zeit verlorene Meldung des Senders wird beim
 n&auml;chsten Kontakt per Handshake bzw. SYNC nachgeholt.</p>
</div>

<div class="card">
 <h2>Gateway</h2>
 <div class="row"><span>Status</span><span class="val" id="status">-</span></div>
 <div class="row"><span>Laufzeit seit Neustart</span><span class="val" id="uptime">-</span></div>
 <div class="row"><span>Wetterabfrage</span><span class="val" id="wx">-</span></div>
 <div class="row"><span>Firmware (Build)</span><span class="val" id="fw">-</span></div>
 <div class="row"><span>WLAN</span><span class="val" id="wifi">-</span></div>
 <div class="row"><span>Letzter Neustart</span><span class="val" id="rst">-</span></div>
 <div class="row"><span>Funkschutz</span><span class="val" id="lnk">-</span></div>
 <div class="row"><span>Verworfene Funkpakete</span><span class="val" id="lnkDrop">-</span></div>
 <p class="hint" id="lnkHint"></p>
 <button id="btnRelearn" onclick="doRelearn()">Sender neu anlernen</button>
 <p class="note">Funkpakete sind verschl&uuml;sselt und gegen Ver&auml;nderung
 und Wiederholung gesch&uuml;tzt. &bdquo;Neu anlernen&ldquo; ist nur n&ouml;tig,
 wenn der Sender neu provisioniert wurde oder vor&uuml;bergehend eine alte
 Sender-Firmware laufen soll: Das Gateway akzeptiert dann den n&auml;chsten
 Paketz&auml;hler und bis dahin auch wieder das ungesicherte Altformat.</p>
</div>

<div class="card">
 <h2>Sender-Schwellwerte</h2>
 <div class="row"><span>Aktiv im Sender</span><span class="val" id="thrCur">-</span></div>
 <div class="row"><span>Aktuelle Distanz</span><span class="val" id="thrDist">-</span></div>
 <form onsubmit="saveThr(event)">
  <div class="pair">
   <div><label>Post erkannt unter (mm)</label><input id="thrFull" type="number" min="10" max="1999" step="1"></div>
   <div><label>Kasten leer &uuml;ber (mm)</label><input id="thrEmpty" type="number" min="11" max="2000" step="1"></div>
  </div>
  <div class="pair">
   <div><label>Akkuwarnung unter (V)</label><input id="thrLow" type="number" min="3" max="4.19" step="0.01"></div>
   <div><label>Warnung aus &uuml;ber (V)</label><input id="thrHigh" type="number" min="3.01" max="4.2" step="0.01"></div>
  </div>
  <button type="submit" id="btnThr">An Sender &uuml;bertragen</button>
 </form>
 <p class="hint" id="thrHint"></p>
 <p class="note">Die Werte werden beim n&auml;chsten Kontakt des Senders
 &uuml;bertragen (sp&auml;testens nach zwei Stunden) und gelten ab dem
 darauffolgenden Zyklus. Der Abstand zwischen beiden Werten verhindert
 Mehrfachmeldungen. Der Sender speichert sie dauerhaft.</p>
</div>

<div class="card">
 <h2>Firmware-Update</h2>
 <input type="file" id="fwFile" accept=".bin">
 <button id="btnOta" onclick="doOta()">Firmware hochladen</button>
 <progress id="otaProg" max="100" value="0" style="width:100%;margin-top:10px;display:none"></progress>
 <p class="note" id="otaMsg">Nur die Gateway-Firmware hochladen
 (<code>.pio/build/gateway/firmware.bin</code> bzw.
 <code>briefkastensensor-gateway-*.bin</code> aus dem Release). Das Gateway
 pr&uuml;ft die Datei und startet danach neu.</p>
</div>

<div class="card">
 <h2>Konfiguration</h2>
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
  <div class="pair">
   <div><label>Breitengrad</label><input name="geo_lat" id="geo_lat" placeholder="z. B. 50.1109"></div>
   <div><label>L&auml;ngengrad</label><input name="geo_lon" id="geo_lon" placeholder="z. B. 8.6821"></div>
  </div>
  <p class="note" style="margin-top:-6px">Standort f&uuml;r die Au&szlig;entemperatur,
  z. B. per Rechtsklick in Google Maps.</p>
  <label>Portal-Passwort f&uuml;r Konfiguration und Firmware (leer = unver&auml;ndert)</label>
  <input name="portal_pass" type="password" autocomplete="new-password">
  <p class="hint" id="pwHint"></p>
  <button type="submit">Speichern und Neustart</button>
  <p class="note">Speichern erfordert das Portal-Passwort (Benutzer: admin).
  Der AES-Schl&uuml;ssel ist nur &uuml;ber die .env Provisionierung &auml;nderbar.</p>
 </form>
</div>
</div>

<script>
const $=id=>document.getElementById(id);
const DEG="\u00B0C";
let cur="uebersicht";
function tab(n){
 cur=n;
 for(const k of ["uebersicht","verlauf","system"]){
  $('p-'+k).classList.toggle('on',k==n);$('t-'+k).classList.toggle('on',k==n);
 }
 if(location.hash!="#"+n)history.replaceState(null,"","#"+n);
 if(n=="verlauf"){loadDays();loadBattery();}
 if(n=="system")loadMailLog();
}
function fmtDur(s){
 if(s<0)return "noch kein Kontakt";
 if(s<120)return s+" s";
 if(s<7200)return Math.round(s/60)+" min";
 if(s<172800)return (s/3600).toFixed(1)+" h";
 return (s/86400).toFixed(1)+" Tage";
}
function f1(v){return v==null?"-":v.toFixed(1);}
let outNow=null;
async function poll(){
 try{
  const d=await (await fetch('/api/status')).json();
  const mail=$('mail');
  mail.textContent=d.valid?(d.mail?"EINGEWORFEN":"leer"):"-";
  mail.className=d.valid?(d.mail?"warn":"ok"):"";
  const batt=$('batt');
  batt.textContent=d.valid?(d.batt?"NIEDRIG":"OK"):"-";
  batt.className=d.valid?(d.batt?"err":"ok"):"";
  $('volt').textContent=d.valid?d.voltage.toFixed(2)+" V":"-";
  $('dist').textContent=d.valid?d.distance+" mm":"-";
  $('seen').textContent=fmtDur(d.last_seen_s);
  $('temp').textContent=d.climate_ok?d.temp.toFixed(1)+" "+DEG:"-";
  $('hum').textContent=d.climate_ok?d.hum.toFixed(1)+" %":"-";
  outNow=d.out_ok?d.out_temp:null;
  $('vIn').textContent=d.climate_ok?d.temp.toFixed(1)+" "+DEG:"-";
  $('vOut').textContent=d.out_ok?d.out_temp.toFixed(1)+" "+DEG:"-";
  $('vDiff').textContent=(d.climate_ok&&d.out_ok)?(d.temp-d.out_temp).toFixed(1)+" K":"-";
  $('geoHint').textContent=d.geo_set?(d.out_ok?"":"Au\u00DFentemperatur derzeit nicht verf\u00FCgbar: "+d.out_err):
   "Kein Standort konfiguriert. Unter System \u2192 Konfiguration Breiten- und L\u00E4ngengrad eintragen.";
  $('status').textContent=d.status;
  $('uptime').textContent=fmtDur(d.uptime_s);
  $('wx').textContent=!d.geo_set?"kein Standort":(d.out_ok?"OK, vor "+fmtDur(d.out_age_s):(d.out_err||"keine Daten"));
  $('wx').className="val "+(d.geo_set&&!d.out_ok?"err":"");
  $('fw').textContent=d.fw;
  $('pwHint').textContent=d.pw_set?"":
   "Noch kein Portal-Passwort gesetzt: Konfiguration und Firmware sind f\u00FCr alle im WLAN \u00E4nderbar.";
  showThr(d);
  $('wifi').textContent=d.rssi+" dBm, "+(d.wifi_outages?(d.wifi_outages==1?"1 Ausfall":d.wifi_outages+" Ausf\u00E4lle")+" seit Neustart, zuletzt "+fmtDur(d.wifi_last_outage_s):"keine Ausf\u00E4lle seit Neustart");
  $('rst').textContent=d.reset_reason;
  const wv=d.thr?d.thr[2]/1000:null;
  if(wv!==warnV){warnV=wv;loadBattery();}
  $('bWarn').textContent=warnV?warnV.toFixed(2)+" V":"-";
  $('lnk').textContent=d.link_legacy?(d.link_learn?"anlernen aktiv":"Altformat erlaubt"):"aktiv (Z\u00E4hler "+d.link_ctr+")";
  $('lnk').className="val "+(d.link_legacy?"warn":"ok");
  $('lnkDrop').textContent="wiederholt: "+d.link_replay+", nicht authentisch: "+d.link_reject;
  $('lnkHint').textContent=d.link_legacy&&!d.link_learn?
   "Der Sender nutzt noch das ungesicherte Altformat. Nach dem Flashen der aktuellen Sender-Firmware wird es automatisch gesperrt.":"";
  const b=$('btnReset');
  b.disabled=d.reset_pending;
  b.textContent=d.reset_pending?"Reset wartet auf Sender...":"Sender-Flags zur\u00FCcksetzen";
 }catch(e){}
}
let thrFilled=false;
function thrText(t){return t?t[0]+" / "+t[1]+" mm, "+(t[2]/1000).toFixed(2)+" / "+(t[3]/1000).toFixed(2)+" V":"-";}
function showThr(d){
 $('thrCur').textContent=!d.valid?"-":(d.thr?thrText(d.thr):"nicht unterst\u00FCtzt");
 $('thrDist').textContent=d.valid?d.distance+" mm":"-";
 let h="";
 if(d.valid&&!d.thr)h="Die Sender-Firmware kennt keine Fernkonfiguration. Sender einmal per USB mit der aktuellen Firmware flashen.";
 else if(d.thr_want)h="Wartet auf Sender: "+thrText(d.thr_want);
 $('thrHint').textContent=h;
 const t=d.thr_want||d.thr;
 if(!thrFilled&&t){
  $('thrFull').value=t[0];$('thrEmpty').value=t[1];
  $('thrLow').value=(t[2]/1000).toFixed(2);$('thrHigh').value=(t[3]/1000).toFixed(2);
  thrFilled=true;
 }
}
async function saveThr(ev){
 ev.preventDefault();
 const f=+$('thrFull').value,e=+$('thrEmpty').value;
 const l=Math.round(+$('thrLow').value*1000),h=Math.round(+$('thrHigh').value*1000);
 if(!(f>=10&&e>f&&e<=2000)){alert("Distanz: 10 mm \u2264 Post erkannt < Kasten leer \u2264 2000 mm");return;}
 if(!(l>=3000&&h>l&&h<=4200)){alert("Akku: 3.00 V \u2264 Warnung < Warnung aus \u2264 4.20 V");return;}
 if(!await ensureAuth())return;
 const r=await fetch('/api/thresholds',{method:'POST',body:new URLSearchParams({full:f,empty:e,low:l,high:h})});
 alert(await r.text());
 poll();
}
async function doRelearn(){
 if(!confirm("Sender neu anlernen? Bis zum n\u00E4chsten Kontakt des Senders sind Wiederholschutz und Altformat-Sperre aufgehoben."))return;
 if(!await ensureAuth())return;
 const r=await fetch('/api/relearn',{method:'POST'});
 alert(await r.text());
 poll();
}
async function doReset(){await fetch('/api/reset',{method:'POST'});poll();}

// ---------- Diagramme ----------
// series: [{d:[[x,y],...],c:Farbe}], o: {x0,x1,gap,ticks:[[x,label]],zero,dots,h}
function drawChart(id,series,o){
 const svg=$(id),W=500,H=o.h||170,L=38,R=8,T=8,B=22;
 const pts=[];
 for(const s of series)for(const p of s.d)if(p[1]!=null&&p[0]>=o.x0&&p[0]<=o.x1)pts.push(p[1]);
 const hl=o.hlines||[];
 if(pts.length<(o.min||2)){
  svg.innerHTML='<text x="250" y="'+(H/2)+'" text-anchor="middle">'+(o.empty||"noch zu wenig Messwerte")+'</text>';return;
 }
 let lo=Math.min(...pts,...hl.map(l=>l[0])),hi=Math.max(...pts,...hl.map(l=>l[0]));
 if(o.zero){lo=Math.min(lo,0);hi=Math.max(hi,0);}
 const span=Math.max(hi-lo,o.minSpan||2);
 const step=[0.05,0.1,0.2,0.5,1,2,5,10,20,50].find(v=>span/v<=5)||50;
 lo=Math.floor((lo-span*.05)/step)*step;hi=Math.ceil((hi+span*.05)/step)*step;
 const X=t=>L+(t-o.x0)/(o.x1-o.x0)*(W-L-R);
 const Y=v=>T+(hi-v)/(hi-lo)*(H-T-B);
 let s='';
 for(let v=lo;v<=hi+1e-9;v+=step){
  s+='<line x1="'+L+'" x2="'+(W-R)+'" y1="'+Y(v)+'" y2="'+Y(v)+'" stroke="'+(o.zero&&Math.abs(v)<1e-9?'#999':'#e3e3e3')+'"/>';
  s+='<text x="'+(L-4)+'" y="'+(Y(v)+4)+'" text-anchor="end">'+(+v.toFixed(2))+'</text>';
 }
 for(const l of hl)s+='<line x1="'+L+'" x2="'+(W-R)+'" y1="'+Y(l[0])+'" y2="'+Y(l[0])+'" stroke="'+l[1]+'" stroke-dasharray="5 4"/>';
 for(const t of o.ticks){
  s+='<line x1="'+X(t[0])+'" x2="'+X(t[0])+'" y1="'+T+'" y2="'+(H-B)+'" stroke="#eee"/>';
  s+='<text x="'+X(t[0])+'" y="'+(H-6)+'" text-anchor="middle">'+t[1]+'</text>';
 }
 for(const ser of series){
  let path='',prev=null;
  for(const p of ser.d){
   if(p[1]==null||p[0]<o.x0||p[0]>o.x1){prev=null;continue;}
   path+=(prev===null||p[0]-prev>o.gap?'M':'L')+X(p[0]).toFixed(1)+' '+Y(p[1]).toFixed(1);
   prev=p[0];
   if(o.dots)s+='<circle cx="'+X(p[0]).toFixed(1)+'" cy="'+Y(p[1]).toFixed(1)+'" r="2" fill="'+ser.c+'"/>';
  }
  s+='<path d="'+path+'" fill="none" stroke="'+ser.c+'" stroke-width="2" stroke-linejoin="round"/>';
 }
 svg.innerHTML=s;
}
function drawBars(id,items,color){
 const svg=$(id),W=500,H=150,L=38,R=8,T=8,B=22;
 if(!items.length){svg.innerHTML='<text x="250" y="75" text-anchor="middle">noch keine Tageswerte</text>';return;}
 const max=Math.max(...items.map(i=>i.v),1);
 const step=[10,20,50,100,200,500,1000,2000,5000].find(v=>max/v<=5)||10000;
 const hi=Math.ceil(max/step)*step;
 const Y=v=>T+(hi-v)/hi*(H-T-B);
 let s='';
 for(let v=0;v<=hi;v+=step){
  s+='<line x1="'+L+'" x2="'+(W-R)+'" y1="'+Y(v)+'" y2="'+Y(v)+'" stroke="#e3e3e3"/>';
  s+='<text x="'+(L-4)+'" y="'+(Y(v)+4)+'" text-anchor="end">'+v+'</text>';
 }
 const bw=(W-L-R)/items.length;
 items.forEach((it,i)=>{
  const x=L+i*bw+bw*.15,w=bw*.7;
  s+='<rect x="'+x.toFixed(1)+'" y="'+Y(it.v).toFixed(1)+'" width="'+w.toFixed(1)+'" height="'+(Y(0)-Y(it.v)).toFixed(1)+'" fill="'+color+'" opacity="'+(it.partial?0.5:1)+'"/>';
  s+='<text x="'+(x+w/2).toFixed(1)+'" y="'+(H-6)+'" text-anchor="middle">'+it.label+'</text>';
 });
 svg.innerHTML=s;
}
function hourTicks(x0,x1){
 const t=[],h=new Date(x0);h.setMinutes(0,0,0);
 for(let x=h.getTime()+36e5;x<x1;x+=36e5){const hr=new Date(x).getHours();if(hr%3==0)t.push([x,hr+":00"]);}
 return t;
}
function rangeText(d,unit){
 const v=d.map(p=>p[1]).filter(x=>x!=null);
 if(!v.length)return "";
 return "min "+Math.min(...v).toFixed(1)+" / max "+Math.max(...v).toFixed(1)+" "+unit;
}
async function loadHistory(){
 try{
  const j=await (await fetch('/api/history')).json();
  const off=Date.now()-j.now*1000;
  const x1=Date.now(),x0=x1-864e5,o={x0,x1,gap:9e5,ticks:hourTicks(x0,x1)};
  const ti=j.s.map(e=>[e[0]*1000+off,e[1]/10]);
  const hu=j.s.map(e=>[e[0]*1000+off,e[2]/10]);
  const ou=j.s.map(e=>[e[0]*1000+off,e[3]==null?null:e[3]/10]);
  const di=j.s.map(e=>[e[0]*1000+off,e[3]==null?null:(e[1]-e[3])/10]);
  drawChart('chT',[{d:ti,c:'#c0392b'}],{...o,h:160});
  drawChart('chH',[{d:hu,c:'#17a589'}],{...o,h:160});
  $('tRange').textContent=rangeText(ti,DEG);
  $('hRange').textContent=rangeText(hu,"%");
  drawChart('chIO',[{d:ti,c:'#c0392b'},{d:ou,c:'#2b6cb0'}],o);
  drawChart('chD',[{d:di,c:'#7d3c98'}],{...o,h:140,zero:true,empty:"noch keine Au\u00DFenwerte"});
 }catch(e){}
}
// Tag (seit 01.01.2020) -> Datum, in UTC gerechnet, damit kein Zeitzonenversatz entsteht
const D0=Date.UTC(2020,0,1);
const dayMs=d=>D0+d*864e5;
const MON=["Jan","Feb","M\u00E4r","Apr","Mai","Jun","Jul","Aug","Sep","Okt","Nov","Dez"];
async function loadDays(){
 try{
  const j=await (await fetch('/api/days')).json();
  const rows=j.d.slice();
  if(j.today)rows.push(j.today.concat([1]));
  const x1=rows.length?dayMs(rows[rows.length-1][0]):Date.now();
  const x0=Math.min(rows.length?dayMs(rows[0][0]):x1,x1-13*864e5);
  const ticks=[];
  if(x1-x0<=45*864e5){
   for(let x=x0;x<=x1;x+=7*864e5){const dt=new Date(x);ticks.push([x,dt.getUTCDate()+"."+(dt.getUTCMonth()+1)+"."]);}
  }else{
   const dt=new Date(x0);let m=Date.UTC(dt.getUTCFullYear(),dt.getUTCMonth()+1,1);
   while(m<=x1){ticks.push([m,MON[new Date(m).getUTCMonth()]]);const n=new Date(m);m=Date.UTC(n.getUTCFullYear(),n.getUTCMonth()+1,1);}
  }
  drawChart('chDays',[
   {d:rows.map(r=>[dayMs(r[0]),r[1]/10]),c:'#c0392b'},
   {d:rows.map(r=>[dayMs(r[0]),r[2]==null?null:r[2]/10]),c:'#2b6cb0'}],
   {x0,x1,gap:1.5*864e5,ticks,dots:true,min:1,empty:"noch keine Tageswerte"});
  // Monate zusammenfassen
  const mon={};
  for(const r of rows){
   const dt=new Date(dayMs(r[0]));
   const k=dt.getUTCFullYear()*100+dt.getUTCMonth();
   const m=mon[k]||(mon[k]={y:dt.getUTCFullYear(),m:dt.getUTCMonth(),kh:0,si:0,so:0,no:0,n:0,cov:0,partial:false});
   m.kh+=r[3]/10;m.si+=r[1]/10;m.n++;m.cov+=r[4];
   if(r[2]!=null){m.so+=r[2]/10;m.no++;}
   if(r[5])m.partial=true;
  }
  const keys=Object.keys(mon).sort().slice(-12);
  drawBars('chKh',keys.map(k=>({label:MON[mon[k].m],v:mon[k].kh,partial:mon[k].partial})),'#7d3c98');
  let h='<tr><th>Monat</th><th class="n">&Oslash; innen</th><th class="n">&Oslash; au&szlig;en</th><th class="n">Kh</th><th class="n">Abdeckung</th></tr>';
  for(const k of keys.slice().reverse()){
   const m=mon[k],days=new Date(Date.UTC(m.y,m.m+1,0)).getUTCDate();
   h+='<tr><td>'+MON[m.m]+' '+m.y+(m.partial?' (lfd.)':'')+'</td><td class="n">'+(m.si/m.n).toFixed(1)+
      '</td><td class="n">'+(m.no?(m.so/m.no).toFixed(1):'-')+'</td><td class="n">'+Math.round(m.kh)+
      '</td><td class="n">'+Math.round(m.cov/days)+' %</td></tr>';
  }
  $('monTable').innerHTML=keys.length?h:"";
 }catch(e){}
}

// ---------- Akku Sender ----------
let warnV=null;
async function loadBattery(){
 try{
  const j=await (await fetch('/api/battery')).json();
  const off=Date.now()-j.now*1000;
  const pts=j.s.map(e=>[e[0]*1000+off,e[1]/1000]);
  const x1=Date.now(),x0=x1-7*864e5;
  const ticks=[];
  for(let k=6;k>=0;k--){const d=new Date(x1-k*864e5);d.setHours(0,0,0,0);if(d.getTime()>x0)ticks.push([d.getTime(),d.getDate()+"."+(d.getMonth()+1)+"."]);}
  const hl=warnV?[[warnV,'#c0392b']]:[];
  drawChart('chB',[{d:pts,c:'#d68910'}],{x0,x1,gap:5*36e5,ticks,dots:true,h:160,minSpan:0.2,hlines:hl});
  $('bNow').textContent=pts.length?pts[pts.length-1][1].toFixed(2)+" V":"-";
  // Trend: lineare Regression ueber 7 Tage, erst ab 2 Tagen Daten
  const w=pts.filter(p=>p[0]>=x0);
  if(w.length>=6&&w[w.length-1][0]-w[0][0]>=2*864e5){
   const n=w.length,mx=w.reduce((a,p)=>a+p[0],0)/n,my=w.reduce((a,p)=>a+p[1],0)/n;
   let sxy=0,sxx=0;for(const p of w){sxy+=(p[0]-mx)*(p[1]-my);sxx+=(p[0]-mx)**2;}
   const mvDay=sxy/sxx*864e5*1000;
   $('bTrend').textContent=(mvDay>=0?"+":"")+mvDay.toFixed(0)+" mV/Tag";
  }else $('bTrend').textContent="-";
  // Tageswerte (Ortszeit)
  const days={};
  for(const p of pts){
   const d=new Date(p[0]);d.setHours(12,0,0,0);
   const k=d.getTime(),e=days[k]||(days[k]={n:0,s:0,lo:9,hi:0});
   e.n++;e.s+=p[1];e.lo=Math.min(e.lo,p[1]);e.hi=Math.max(e.hi,p[1]);
  }
  const ks=Object.keys(days).map(Number).sort((a,b)=>a-b);
  const today=new Date(x1);today.setHours(12,0,0,0);
  const dx1=today.getTime()+1.5*864e5,dx0=Math.min(ks.length?ks[0]:dx1,today.getTime()-13*864e5)-0.5*864e5;
  const dticks=[];
  for(let x=today.getTime();x>dx0;x-=7*864e5){const d=new Date(x);dticks.unshift([x,d.getDate()+"."+(d.getMonth()+1)+"."]);}
  drawChart('chBDays',[
   {d:ks.map(k=>[k,days[k].lo]),c:'#f0c27b'},
   {d:ks.map(k=>[k,days[k].hi]),c:'#f0c27b'},
   {d:ks.map(k=>[k,days[k].s/days[k].n]),c:'#d68910'}],
   {x0:dx0,x1:dx1,gap:1.5*864e5,ticks:dticks,dots:true,min:1,h:160,minSpan:0.2,hlines:hl,empty:"noch keine Tageswerte"});
 }catch(e){}
}

// ---------- E-Mail ----------
function esc(t){return String(t).replace(/[&<>]/g,c=>({'&':'&amp;','<':'&lt;','>':'&gt;'}[c]));}
async function loadMailLog(){
 try{
  const d=await (await fetch('/api/maillog')).json();
  const off=d.now?Date.now()-d.now*1000:0;
  const bt=$('btnTest');
  bt.disabled=d.test_pending;
  bt.textContent=d.test_pending?"Testmail wird gesendet...":"Testmail senden";
  const st=$('mlState');
  if(!d.valid){st.textContent="noch kein Versand";st.className="val";$('mlTable').innerHTML="";$('mlHint').textContent="";return;}
  st.textContent=(d.ok?"erfolgreich":"FEHLGESCHLAGEN")+" ("+d.source+")";
  st.className="val "+(d.ok?"ok":"err");
  $('mlSubj').textContent=d.subject+" an "+d.recipients+" Empf.";
  $('mlTime').textContent=d.ts?new Date(d.ts*1000+off).toLocaleString('de-DE'):"ohne Uhrzeit";
  let h='<tr><th>#</th><th>Uhrzeit</th><th>Dauer</th><th>Ergebnis</th></tr>';
  for(const a of d.attempts){
   h+='<tr><td>'+a.nr+'</td><td>'+(a.ts?new Date(a.ts*1000+off).toLocaleTimeString('de-DE'):'-')+
      '</td><td>'+(a.dur_ms/1000).toFixed(1)+' s</td><td class="'+(a.ok?'ok':'err')+'">'+
      (a.ok?'OK':esc(a.err))+'</td></tr>';
  }
  $('mlTable').innerHTML=h;
  const tlsFail=!d.ok&&d.attempts.some(a=>/-9984|X509|verif/i.test(a.err));
  $('mlHint').textContent=tlsFail?
   "Die Zertifikatspr\u00FCfung von smtp.gmail.com ist fehlgeschlagen. Vermutlich hat Google die Zertifikatskette ge\u00E4ndert: google_roots.h aktualisieren und neue Firmware einspielen.":"";
 }catch(e){}
}
async function doTest(){
 if(!confirm("Testmail an alle Empf\u00E4nger senden?"))return;
 const r=await fetch('/api/testmail',{method:'POST'});
 if(!r.ok)alert(await r.text());
 loadMailLog();
}

// ---------- Konfiguration und Firmware ----------
// Vor schreibenden Aktionen anmelden: ein kleiner geschuetzter Request
// loest den Login-Dialog des Browsers aus, bevor Daten gesendet werden
async function ensureAuth(){
 try{if((await fetch('/api/auth')).ok)return true;}catch(e){}
 alert("Anmeldung fehlgeschlagen. Benutzer: admin, Passwort: Portal-Passwort.");
 return false;
}
async function saveConfig(ev){
 ev.preventDefault();
 if(!await ensureAuth())return;
 const r=await fetch('/api/config',{method:'POST',body:new URLSearchParams(new FormData(ev.target))});
 alert(await r.text());
}
async function loadConfig(){
 try{
  const d=await (await fetch('/api/config')).json();
  for(const k of ["wifi_ssid","smtp_user","recipients","geo_lat","geo_lon"])$(k).value=d[k]||"";
 }catch(e){}
}
async function doOta(){
 const f=$('fwFile').files[0],msg=$('otaMsg');
 if(!f){alert("Bitte zuerst eine .bin-Datei ausw\u00E4hlen.");return;}
 if(!await ensureAuth())return;
 if(!confirm("Firmware \""+f.name+"\" ("+(f.size/1024).toFixed(0)+" kB) auf das Gateway spielen?"))return;
 const prog=$('otaProg'),btn=$('btnOta');
 btn.disabled=true;prog.style.display="block";prog.value=0;
 msg.textContent="Upload l\u00E4uft...";
 const fd=new FormData();fd.append('firmware',f,f.name);
 const x=new XMLHttpRequest();
 x.open('POST','/api/ota');
 x.upload.onprogress=e=>{if(e.lengthComputable)prog.value=e.loaded/e.total*100;};
 x.onload=()=>{
  if(x.status==200){prog.value=100;msg.textContent=x.responseText+" Die Seite l\u00E4dt in 15 Sekunden neu.";setTimeout(()=>location.reload(),15000);}
  else{msg.textContent="Fehler: "+x.responseText;btn.disabled=false;}
 };
 x.onerror=()=>{msg.textContent="Verbindung w\u00E4hrend des Uploads abgebrochen.";btn.disabled=false;};
 x.send(fd);
}

function tabFromHash(){
 const n=(location.hash||"").slice(1);
 tab(["uebersicht","verlauf","system"].includes(n)?n:"uebersicht");
}
window.addEventListener("hashchange",tabFromHash);
tabFromHash();
poll();loadHistory();loadConfig();
setInterval(poll,5000);setInterval(loadHistory,60000);
setInterval(()=>{if(cur=="system")loadMailLog();},5000);
setInterval(()=>{if(cur=="verlauf")loadDays();},600000);
setInterval(()=>{if(cur=="verlauf")loadBattery();},300000);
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
        Serial.println("Warnung: Kein Portal-Passwort, Konfiguration und Firmware sind im LAN offen");
    }

    server_.on("/", HTTP_GET, [this]() { handleRoot(); });
    server_.on("/api/status", HTTP_GET, [this]() { handleApiStatus(); });
    server_.on("/api/reset",  HTTP_POST, [this]() { handleApiReset(); });
    server_.on("/api/config", HTTP_GET,  [this]() { handleApiConfig(); });
    server_.on("/api/config", HTTP_POST, [this]() { handleApiConfig(); });
    server_.on("/api/history", HTTP_GET, [this]() { handleApiHistory(); });
    server_.on("/api/days", HTTP_GET, [this]() { handleApiDays(); });
    server_.on("/api/battery", HTTP_GET, [this]() { handleApiBattery(); });
    server_.on("/api/maillog", HTTP_GET, [this]() { handleApiMailLog(); });
    server_.on("/api/testmail", HTTP_POST, [this]() { handleApiTestMail(); });
    server_.on("/api/thresholds", HTTP_POST, [this]() { handleApiThresholds(); });
    server_.on("/api/relearn", HTTP_POST, [this]() { handleApiRelearn(); });
    server_.on("/api/auth", HTTP_GET, [this]() {
        if (!requireAuth()) return;
        server_.send(200, "text/plain", "ok");
    });
    server_.on("/api/ota", HTTP_POST,
               [this]() { handleOtaFinish(); },
               [this]() { handleOtaUpload(); });
    server_.onNotFound([this]() { server_.send(404, "text/plain", "Nicht gefunden"); });
    server_.begin();

    climate_log_.begin();
    batt_log_.begin();

    // Vorgemerkte Sender-Schwellwerte ueberstehen einen Neustart
    Preferences p;
    if (p.begin("gw_state", true)) {
        String raw = p.getString("thr_want", "");
        p.end();
        if (raw.length() > 0 && thr_want_.parse(raw.c_str())) {
            thr_pending_ = true;
            Serial.print("Schwellwerte warten auf Sender: ");
            Serial.println(raw);
        }
    }

    startMdns();
    return true;
}

// mDNS: Portal unter http://briefkastensensor.local/ erreichbar
void WebPortal::startMdns() {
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
}

// Nach einer WLAN-Neuverbindung mDNS neu starten, damit der Name
// briefkastensensor.local sicher wieder (mit ggf. neuer IP) antwortet.
// Der Webserver selbst laeuft weiter.
void WebPortal::onNetworkRestored() {
    MDNS.end();
    startMdns();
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
    if (!climate_log_.due((uint32_t)now)) return;

    float temp, hum;
    if (!climate_(temp, hum) || isnan(temp) || isnan(hum)) return;

    float out = 0;
    uint32_t age = 0;
    bool out_ok = weather_ && weather_->get(out, age);
    climate_log_.add((uint32_t)now, temp, hum, out_ok, out);
}

void WebPortal::updateRemote(uint8_t mail, uint8_t batt, float voltage, uint16_t distance,
                             const SenderThresholds* thr) {
    // Akkuverlauf (nur mit gueltiger Uhr, sonst fehlt der Zeitbezug)
    time_t now;
    if (clockValid(now)) batt_log_.add((uint32_t)now, voltage);

    remote_.thr_valid    = thr != nullptr;
    if (thr) remote_.thr = *thr;
    remote_.valid        = true;
    remote_.mail_flag    = mail;
    remote_.batt_flag    = batt;
    remote_.voltage      = voltage;
    remote_.distance     = distance;
    remote_.last_seen_ms = millis();
}

bool WebPortal::thresholdsPending(SenderThresholds& want) const {
    if (thr_pending_) want = thr_want_;
    return thr_pending_;
}

static void storeThresholdsWanted(const String& value) {
    Preferences p;
    if (p.begin("gw_state", false)) {
        if (value.length() > 0) p.putString("thr_want", value);
        else p.remove("thr_want");
        p.end();
    }
}

void WebPortal::clearThresholdsPending() {
    thr_pending_ = false;
    storeThresholdsWanted("");
}

// Funkschutz zuruecksetzen (Anmeldung wie Konfiguration)
void WebPortal::handleApiRelearn() {
    if (!requireAuth()) return;
    if (!link_) {
        server_.send(500, "text/plain", "Funkschutz nicht verfuegbar");
        return;
    }
    link_->relearn();
    server_.send(200, "text/plain",
                 "Neu anlernen aktiv. Das naechste Paket des Senders setzt den Zaehler.");
}

// Neue Sender-Schwellwerte vormerken (Anmeldung wie Konfiguration)
void WebPortal::handleApiThresholds() {
    if (!requireAuth()) return;
    String text = server_.arg("full") + "," + server_.arg("empty") + "," +
                  server_.arg("low") + "," + server_.arg("high");
    SenderThresholds t;
    if (!t.parse(text.c_str())) {
        server_.send(400, "text/plain", "Ungueltige Schwellwerte: " + text);
        return;
    }
    if (remote_.thr_valid && t == remote_.thr) {
        // Entspricht dem Stand im Sender: nichts zu uebertragen
        clearThresholdsPending();
        server_.send(200, "text/plain", "Der Sender nutzt diese Werte bereits.");
        return;
    }
    thr_want_ = t;
    thr_pending_ = true;
    storeThresholdsWanted(t.toString());
    Serial.print("Portal: Schwellwerte vorgemerkt ");
    Serial.println(t.toString());
    server_.send(200, "text/plain",
                 "Vorgemerkt. Die Werte werden beim naechsten Kontakt des Senders uebertragen.");
}

// ------------------------------------------------------------
// HTTP Basic Auth fuer schreibende Aktionen (Konfiguration, Firmware),
// sofern ein Portal-Passwort hinterlegt ist. Anzeige, Testmail und
// Flag-Reset sind bewusst ohne Anmeldung erreichbar.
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
    // Ohne Anmeldung erreichbar (Anzeige bzw. harmlose Aktion)
    server_.send_P(200, "text/html", PAGE_HTML);
}

void WebPortal::handleApiStatus() {
    // Ohne Anmeldung erreichbar (Anzeige bzw. harmlose Aktion)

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
    json += ",\"thr\":" + (remote_.thr_valid ? String("[") + remote_.thr.toString() + "]" : String("null"));
    json += ",\"thr_want\":" + (thr_pending_ ? String("[") + thr_want_.toString() + "]" : String("null"));
    json += ",\"climate_ok\":" + String(climate_ok ? "true" : "false");
    json += ",\"temp\":" + String(temp, 1);
    json += ",\"hum\":" + String(hum, 1);
    json += ",\"status\":\"" + jsonEscape(status_text_ ? *status_text_ : String("")) + "\"";
    json += ",\"fw\":\"" + String(FW_BUILD) + "\"";
    json += ",\"fw_id\":\"" + String(FW_ID) + "\"";
    json += ",\"pw_set\":" + String(pass_.length() > 0 ? "true" : "false");
    json += ",\"uptime_s\":" + String(millis() / 1000UL);
    if (link_) json += String(",") + link_->statusJson();
    json += ",\"rssi\":" + String(WiFi.RSSI());
    json += ",\"wifi_outages\":" + String(wifi_outages_);
    json += ",\"wifi_last_outage_s\":" + String(wifi_last_outage_s_);
    json += ",\"reset_reason\":\"" + String(resetReasonText()) + "\"";

    // Aussentemperatur (Open-Meteo)
    float out = 0;
    uint32_t out_age = 0;
    bool out_ok = weather_ && weather_->get(out, out_age);
    json += ",\"geo_set\":" + String(weather_ && weather_->configured() ? "true" : "false");
    json += ",\"out_ok\":" + String(out_ok ? "true" : "false");
    json += ",\"out_temp\":" + String(out, 1);
    json += ",\"out_age_s\":" + String(out_age);
    json += ",\"out_err\":\"" + jsonEscape(weather_ ? weather_->lastError() : String("")) + "\"";
    json += "}";
    server_.send(200, "application/json", json);
}

// ------------------------------------------------------------
// 24-h-Verlauf: {"now":UNIX,"s":[[ts,temp10,hum10,out10|null],...]}
// ------------------------------------------------------------
// Akkuverlauf des Senders: {"now":UNIX,"s":[[ts,mv],...]}
void WebPortal::handleApiBattery() {
    // Ohne Anmeldung erreichbar (Anzeige)
    time_t now;
    bool valid = clockValid(now);
    server_.send(200, "application/json", batt_log_.json(valid ? (uint32_t)now : 0));
}

void WebPortal::handleApiHistory() {
    // Ohne Anmeldung erreichbar (Anzeige)
    time_t now;
    bool valid = clockValid(now);
    server_.send(200, "application/json",
                 climate_log_.historyJson(valid ? (uint32_t)now : 0));
}

// ------------------------------------------------------------
// Tagesstatistik: {"d":[[day,in10,out10|null,kh10,cover],...],"today":[...]|null}
// day = Tage seit 01.01.2020 (Ortszeit)
// ------------------------------------------------------------
void WebPortal::handleApiDays() {
    // Ohne Anmeldung erreichbar (Anzeige)
    server_.send(200, "application/json", climate_log_.daysJson());
}

// ------------------------------------------------------------
// Protokoll des letzten Versandzyklus als JSON
// ------------------------------------------------------------
void WebPortal::handleApiMailLog() {
    // Ohne Anmeldung erreichbar (Anzeige bzw. harmlose Aktion)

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
    // Ohne Anmeldung erreichbar (Anzeige bzw. harmlose Aktion)
    if (test_pending_) {
        server_.send(409, "text/plain", "Es wird bereits eine Testmail gesendet.");
        return;
    }
    test_pending_ = true;
    Serial.println("Portal: Testmail an die Empfaenger angefordert");
    server_.send(200, "text/plain", "Testmail vorgemerkt");
}

// ------------------------------------------------------------
// Firmware-Upload (OTA). Wird vom WebServer blockweise aufgerufen.
// Sicherheitsregeln:
//  - mit gesetztem Portal-Passwort nur nach gueltiger Anmeldung,
//    ohne Passwort offen fuer alle Geraete im LAN (bewusste Wahl)
//  - Datei muss die Gateway-Kennung FW_ID enthalten
//  - Update.end(true) prueft das Image, erst dann wird die neue
//    Partition als Startpartition gesetzt
// ------------------------------------------------------------
void WebPortal::scanFirmwareId(const uint8_t* data, size_t len) {
    if (ota_id_found_) return;

    // Ende des vorigen Blocks voranstellen, damit eine Kennung ueber
    // eine Blockgrenze hinweg ebenfalls gefunden wird
    static uint8_t scan[HTTP_UPLOAD_BUFLEN + sizeof(ota_tail_)];
    size_t n = 0;
    memcpy(scan, ota_tail_, ota_tail_len_);
    n += ota_tail_len_;
    size_t take = len > HTTP_UPLOAD_BUFLEN ? HTTP_UPLOAD_BUFLEN : len;
    memcpy(scan + n, data, take);
    n += take;

    for (size_t i = 0; i + FW_ID_LEN <= n; i++) {
        if (scan[i] == (uint8_t)FW_ID[0] && memcmp(scan + i, FW_ID, FW_ID_LEN) == 0) {
            ota_id_found_ = true;
            return;
        }
    }

    ota_tail_len_ = n < FW_ID_LEN - 1 ? n : FW_ID_LEN - 1;
    memcpy(ota_tail_, scan + n - ota_tail_len_, ota_tail_len_);
}

void WebPortal::handleOtaUpload() {
    HTTPUpload& up = server_.upload();

    if (up.status == UPLOAD_FILE_START) {
        ota_active_   = false;
        ota_ok_       = false;
        ota_id_found_ = false;
        ota_bytes_    = 0;
        ota_tail_len_ = 0;
        ota_err_      = "";

        // Ohne Portal-Passwort ist das Update bewusst offen (Heimnetz),
        // mit Passwort ist eine gueltige Anmeldung erforderlich
        if (pass_.length() > 0 && !server_.authenticate("admin", pass_.c_str())) {
            ota_err_ = "Nicht angemeldet.";
            return;
        }
        Serial.print("OTA: Upload gestartet, Datei ");
        Serial.println(up.filename);
        if (!Update.begin(UPDATE_SIZE_UNKNOWN, U_FLASH)) {
            ota_err_ = String("Update kann nicht starten: ") + Update.errorString();
            return;
        }
        ota_active_ = true;

    } else if (up.status == UPLOAD_FILE_WRITE) {
        if (!ota_active_) return;
        // Der Upload laeuft in der Hauptschleife, Watchdog fuettern
        esp_task_wdt_reset();
        scanFirmwareId(up.buf, up.currentSize);
        if (Update.write(up.buf, up.currentSize) != up.currentSize) {
            ota_err_ = String("Schreibfehler: ") + Update.errorString();
            Update.abort();
            ota_active_ = false;
            return;
        }
        ota_bytes_ += up.currentSize;

    } else if (up.status == UPLOAD_FILE_END) {
        if (!ota_active_) return;
        ota_active_ = false;
        if (!ota_id_found_) {
            Update.abort();
            ota_err_ = "Die Datei ist keine Gateway-Firmware (Kennung fehlt). "
                       "Sender- oder Provisionierungs-Firmware erwischt?";
            Serial.println("OTA: abgelehnt, Gateway-Kennung fehlt");
            return;
        }
        if (!Update.end(true)) {
            ota_err_ = String("Image ungueltig: ") + Update.errorString();
            Serial.println("OTA: " + ota_err_);
            return;
        }
        ota_ok_ = true;
        Serial.print("OTA: erfolgreich, ");
        Serial.print(ota_bytes_);
        Serial.println(" Bytes geschrieben");

    } else if (up.status == UPLOAD_FILE_ABORTED) {
        if (ota_active_) Update.abort();
        ota_active_ = false;
        ota_err_ = "Upload abgebrochen.";
        Serial.println("OTA: Upload abgebrochen");
    }
}

void WebPortal::handleOtaFinish() {
    if (!requireAuth()) return;

    if (ota_ok_) {
        server_.send(200, "text/plain",
                     "Update erfolgreich (" + String(ota_bytes_ / 1024) +
                     " kB). Das Gateway startet neu.");
        restart_at_ms_ = millis() + 1500;
    } else {
        server_.send(400, "text/plain",
                     ota_err_.length() ? ota_err_ : String("Keine Datei empfangen."));
    }
}

void WebPortal::handleApiReset() {
    // Ohne Anmeldung erreichbar (Anzeige bzw. harmlose Aktion)
    reset_pending_ = true;
    Serial.println("Portal: Flag-Reset vorgemerkt");
    server_.send(200, "text/plain", "Reset vorgemerkt");
}

void WebPortal::handleApiConfig() {
    // Lesen ist offen (nur unkritische Werte), Speichern erfordert
    // bei gesetztem Portal-Passwort eine Anmeldung
    if (server_.method() != HTTP_GET && !requireAuth()) return;

    if (server_.method() == HTTP_GET) {
        // Nur unkritische Werte ausliefern, Passwoerter niemals anzeigen
        String json = "{";
        json += "\"wifi_ssid\":\"" + jsonEscape(cfg_->readString("wifi_ssid")) + "\"";
        json += ",\"smtp_user\":\"" + jsonEscape(cfg_->readString("smtp_user")) + "\"";
        json += ",\"recipients\":\"" + jsonEscape(cfg_->readString("recipients")) + "\"";
        json += ",\"geo_lat\":\"" + jsonEscape(cfg_->readString("geo_lat")) + "\"";
        json += ",\"geo_lon\":\"" + jsonEscape(cfg_->readString("geo_lon")) + "\"";
        json += "}";
        server_.send(200, "application/json", json);
        return;
    }

    // POST: zuerst alle Eingaben pruefen, damit bei einem Fehler
    // nichts teilweise gespeichert wird
    // Standort fuer die Aussentemperatur: pruefen und normalisieren
    struct Geo { const char* key; float min_v; float max_v; const char* name; };
    const Geo geo[] = {{"geo_lat", -90, 90, "Breitengrad"}, {"geo_lon", -180, 180, "Laengengrad"}};
    String geo_norm[2];
    for (const Geo& g : geo) {
        if (!server_.hasArg(g.key)) continue;
        String raw = server_.arg(g.key);
        raw.trim();
        if (raw.length() == 0) continue;
        String norm;
        if (!WeatherClient::normalizeCoord(raw, g.min_v, g.max_v, norm)) {
            server_.send(400, "text/plain", String("Ungueltiger ") + g.name + ": " + raw);
            return;
        }
        geo_norm[&g - geo] = norm;
    }

    // Werte uebernehmen, leere Passwortfelder lassen den
    // gespeicherten Wert unveraendert
    bool changed = false;
    for (int i = 0; i < 2; i++) {
        if (geo_norm[i].length() > 0 && geo_norm[i] != cfg_->readString(geo[i].key)) {
            changed |= cfg_->writeString(geo[i].key, geo_norm[i]);
        }
    }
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
    const char* secrets[] = {"wifi_pass", "smtp_pass", "portal_pass"};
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
