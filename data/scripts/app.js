"use strict";

function $(id) { return document.getElementById(id); }
function setMsg(id, text, ok) {
  var el = $(id); if (!el) return;
  el.textContent = text;
  el.style.color = ok ? "#2e7d32" : "#d32f2f";
}
// Any 401 from the device means the session expired -> back to login.
function guard(r) { if (r.status === 401) { window.location.href = "/"; throw new Error("unauth"); } return r; }

// ---------- tab switching ----------
function showContent(menuId) {
  var sections = document.querySelectorAll(".content-div");
  for (var i = 0; i < sections.length; i++) {
    var on = sections[i].id === menuId;
    sections[i].style.display = on ? "block" : "none";
    sections[i].classList.toggle("active", on);
  }
  var menus = document.querySelectorAll(".main_menu");
  for (var j = 0; j < menus.length; j++) menus[j].classList.remove("active");
  var active = document.querySelector(".menu-" + menuId.split("-")[1]);
  if (active) active.classList.add("active");
  // Fresh data as soon as a tab opens (functions are defined further down).
  if (menuId === "menu-1" && typeof loadHomeLog === "function") loadHomeLog();
  if (menuId === "menu-3" && typeof loadProtection === "function") loadProtection();
}

function viewPassword(id) {
  var el = $(id);
  el.type = el.type === "password" ? "text" : "password";
}

// ---------- live readings (3-phase V/I/P/E) ----------
function n1(x) { return Number(x).toFixed(1); }
function n2(x) { return Number(x).toFixed(2); }
function n3(x) { return Number(x).toFixed(3); }

function applyReadings(d) {
  $("v1").textContent = n1(d.v1); $("v2").textContent = n1(d.v2); $("v3").textContent = n1(d.v3);
  $("i1").textContent = n2(d.i1); $("i2").textContent = n2(d.i2); $("i3").textContent = n2(d.i3);
  $("p1").textContent = n1(d.p1); $("p2").textContent = n1(d.p2); $("p3").textContent = n1(d.p3);
  $("e1").textContent = n3(d.e1); $("e2").textContent = n3(d.e2); $("e3").textContent = n3(d.e3);
  // Cumulative (lifetime, flash-backed) energy per phase.
  $("c1").textContent = n3(d.c1); $("c2").textContent = n3(d.c2); $("c3").textContent = n3(d.c3);

  // Inverter (4th channel). Not included in the totals below.
  if ($("v4")) {
    $("v4").textContent = n1(d.v4); $("i4").textContent = n2(d.i4);
    $("p4").textContent = n1(d.p4); $("e4").textContent = n3(d.e4);
    $("c4").textContent = n3(d.c4);
  }

  // Totals: power summed live; Total Energy = sum of the phases' cumulative energy.
  $("pT").textContent = n1(Number(d.p1) + Number(d.p2) + Number(d.p3));
  $("eT").textContent = n3(Number(d.c1) + Number(d.c2) + Number(d.c3));

  var t = (d.stmTime && d.stmTime.length) ? d.stmTime : "—";
  // Home tab and Settings > Device Time both show the STM32 RTC time.
  $("systemTime").textContent = t;
  if ($("rtcTime")) $("rtcTime").textContent = t;
  // Main module firmware (from its event frames; "" until it has sent one).
  if ($("stmVersion")) $("stmVersion").textContent = d.stmVer ? "v" + d.stmVer : "not reported yet";
  if ($("battV")) $("battV").textContent = n1(d.batt);
  var battLow = Number(d.batt) < 1.5;
  if ($("batteryChip")) $("batteryChip").classList.toggle("low", battLow);
  showWarn("battWarnTitle", "battWarnText", battLow);

  // Power-flow arrows (relayStatus bits 0-9) and the UPS aux badge (bit 10).
  lastRelay = Number(d.relayStatus) || 0;
  drawFlows(lastRelay);

  drawAlarms(Number(d.al) || 0);

  // Contactor feedback: d.cf bit0 = CF1 ... bit6 = CF7 (1 = ON).
  var cf = Number(d.cf) || 0;
  for (var c = 0; c < 7; c++) {
    var chip = $("cf" + (c + 1));
    if (!chip) continue;
    var on = (cf >> c) & 1;
    chip.classList.toggle("on", !!on);
    chip.querySelector(".cs").textContent = on ? "ON" : "OFF";
  }
}

// ---------- overload / over-power alarms (Home tab SVG) ----------
// d.al bits (STM event flag bits 11..23): overloads 0 R, 1 R-Y, 2 R-B, 3 Y, 4 Y-R, 5 Y-B,
// 6 B, 7 B-Y, 8 B-R, 9 Inverter; 10 Inverter over power, 11 changeover not possible,
// 12 inverter cannot take the load. A red blinking banner covers the header of the
// source line's box while the alarm is present; 11 and 12 show above the boxes. The STM
// event is also written to the event log, so Recent Events is refreshed on any change.
var AL_TARGETS = [["L2", "L3"], ["L1", "L3"], ["L2", "L1"]];   // aux outputs, in bit order
var lastAlarm = -1;
function drawAlarms(al) {
  for (var k = 0; k < 4; k++) {
    var txt = "";
    if (k < 3) {
      // Box blinks only for the main relay overload; an aux relay overload (this line
      // feeding another output) blinks just the _|_ tap line under the box.
      var bits = (al >> (k * 3)) & 7;
      if (bits & 1) txt = "RYB".charAt(k) + " OVERLOAD";   // supply boxes are named R / Y / B
      var tap = $("tap" + (k + 1));
      if (tap) tap.classList.toggle("alarm", !!(bits & 6));
    } else {
      var ol = (al >> 9) & 1, op = (al >> 10) & 1;
      txt = ol && op ? "OVERLOAD + OVER PWR" : op ? "INV OVER POWER" : ol ? "INV OVERLOAD" : "";
    }
    var g = $("al" + (k + 1)), bx = $("bx" + (k + 1)), t = $("al" + (k + 1) + "t");
    if (g) g.classList.toggle("off", !txt);
    if (bx) bx.classList.toggle("alarm", !!txt);
    if (t && txt) {
      t.textContent = txt;
      t.style.fontSize = txt.length > 18 ? "6px" : txt.length > 14 ? "7px" : txt.length > 12 ? "8px" : "";
    }
  }
  updateAlert(al);
  if (lastAlarm !== -1 && al !== lastAlarm && typeof loadHomeLog === "function") loadHomeLog();
  lastAlarm = al;
}

// ---------- changeover alert (d.al bits 11 / 12) ----------
// Shown inside the Home page (not a full-screen popup) while the alert is on. The user
// types the PIN and presses OK to tell the STM the load is reduced. The box stays until
// the STM clears the bit, so a lost acknowledgement can simply be sent again.
var lastRelay = 0, alertBits = 0, alertAl = 0, alertBusy = false;
var AL_AUX_TRIP = 0x1B6;   // d.al bits 1,2,4,5,7,8: aux relay tripped on overload

// Outputs with no supply (not counting lines tripped by their own overload).
function deadOutputs(rs, al) {
  var FEED = [0x111, 0x04A, 0x0A4], out = [];   // main + aux relay bits feeding L1, L2, L3
  for (var k = 0; k < 3; k++) {
    if (!(rs & FEED[k]) && !(rs & 0x200) && !((al >> (k * 3)) & 1)) out.push("L" + (k + 1));
  }
  return out.join(", ");
}

function fillAlert() {
  var ph = deadOutputs(lastRelay, alertAl), on = ph || "the affected phase";
  var ask = " Switch off the heavy loads on <b>" + on + "</b>, then enter the PIN and press OK.";
  if (alertBits & 1) {
    $("alertTitle").textContent = (ph ? ph + ": c" : "C") + "hangeover not done";
    $("alertText").innerHTML = "Switching over may cause an <b>overload</b>, so it was not done." + ask;
  } else {
    $("alertTitle").textContent = "Inverter not switched on";
    $("alertText").innerHTML = "The last load is above the inverter <b>power limit</b>, so the inverter was not switched on." + ask;
  }
}

// ---------- overload trip notice (d.al bits 0..10) ----------
// Shown only while a relay is tripped on overload / over power (not for the changeover
// alert): tells the user to reduce the load and reset the trip on the main module.
function updateTrip(al) {
  var box = $("tripPop");
  if (!box) return;
  var mainTrip = [];
  for (var k = 0; k < 3; k++) if ((al >> (k * 3)) & 1) mainTrip.push("L" + (k + 1));
  var tripped = [];
  if (mainTrip.length) tripped.push("the <b>" + mainTrip.join(", ") + "</b> main relay" + (mainTrip.length > 1 ? "s" : ""));
  // Aux relays by name, e.g. "L1→L2" = L1 line feeding the L2 output (R-Y aux).
  var auxTrip = [];
  for (var k = 0; k < 3; k++) {
    if ((al >> (k * 3 + 1)) & 1) auxTrip.push("L" + (k + 1) + "→" + AL_TARGETS[k][0]);
    if ((al >> (k * 3 + 2)) & 1) auxTrip.push("L" + (k + 1) + "→" + AL_TARGETS[k][1]);
  }
  if (auxTrip.length) tripped.push("the <b>" + auxTrip.join(", ") + "</b> aux relay" + (auxTrip.length > 1 ? "s" : ""));
  if ((al >> 9) & 3) tripped.push("the <b>inverter</b>");
  if (!tripped.length) {
    box.style.display = "none";
    $("tripMsg").textContent = "";
    if ($("tripPin")) $("tripPin").value = "";
    return;
  }
  var plural = tripped.length > 1 || mainTrip.length > 1 || auxTrip.length > 1;
  var t = tripped.length > 1 ? tripped.slice(0, -1).join(", ") + " and " + tripped[tripped.length - 1]
                             : tripped[0];
  t += plural ? " are" : " is";
  $("tripText").innerHTML = t.charAt(0).toUpperCase() + t.slice(1) + " tripped on overload." +
    " Reduce the load, then enter the PIN and press <b>Reset</b>" +
    " (or hold <b>SW1 + SW2 for 3 seconds</b> on the main module).";
  box.style.display = "block";
}

// Ask the STM to reset the overload trip (userFlags bit1). The box closes by itself
// when the STM clears the overload bits; if the load is still too high it trips again.
var tripBusy = false;
function resetOverload() {
  if (tripBusy) return;
  var pinEl = $("tripPin"), pin = pinEl ? pinEl.value.trim() : "";
  if (!/^\d{4}$/.test(pin)) { setMsg("tripMsg", "Enter your 4-digit PIN.", false); return; }
  tripBusy = true;
  if ($("tripOk")) $("tripOk").disabled = true;
  setMsg("tripMsg", "Sending…", true);
  fetch("/api/resetOverload", { method: "POST", headers: { "Content-Type": "application/json" }, body: JSON.stringify({ authPin: pin }) })
    .then(guard)
    .then(function (r) { return r.text().then(function (t) {
      setMsg("tripMsg", r.ok ? "Reset sent. Waiting for the main module…" : t, r.ok);
      if (r.ok && pinEl) pinEl.value = "";
    }); })
    .catch(function () { setMsg("tripMsg", "Request failed.", false); })
    .then(function () { tripBusy = false; if ($("tripOk")) $("tripOk").disabled = false; });
}

function updateAlert(al) {
  updateTrip(al);
  var bits = (al >> 11) & 3, fresh = bits & ~alertBits;
  alertBits = bits;
  alertAl = al;
  var box = $("alertPop");
  if (!box) return;
  if (!bits) {
    box.style.display = "none";
    $("alertMsg").textContent = "";
    if ($("alertPin")) $("alertPin").value = "";
    return;
  }
  if (fresh) $("alertMsg").textContent = "";
  fillAlert();
  box.style.display = "block";
}

function ackAlert() {
  if (alertBusy) return;
  var pinEl = $("alertPin"), pin = pinEl ? pinEl.value.trim() : "";
  if (!/^\d{4}$/.test(pin)) { setMsg("alertMsg", "Enter your 4-digit PIN.", false); return; }
  alertBusy = true;
  if ($("alertOk")) $("alertOk").disabled = true;
  setMsg("alertMsg", "Sending…", true);
  fetch("/api/ackAlert", { method: "POST", headers: { "Content-Type": "application/json" }, body: JSON.stringify({ authPin: pin }) })
    .then(guard)
    .then(function (r) { return r.text().then(function (t) {
      // The box closes by itself when the STM clears the alert bit.
      setMsg("alertMsg", r.ok ? "Acknowledged. Waiting for the main module…" : t, r.ok);
      if (r.ok && pinEl) pinEl.value = "";
    }); })
    .catch(function () { setMsg("alertMsg", "Request failed.", false); })
    .then(function () { alertBusy = false; if ($("alertOk")) $("alertOk").disabled = false; });
}

// ---------- power-flow arrows (Home tab SVG) ----------
// relayStatus bit -> arrows it shows. Arrow id flSO: source S (0=L1 1=L2 2=L3 3=UPS) feeds
// output O (0=R 1=Y 2=B). Aux relay xyAux = line x feeds output y (STM main.c): e.g. when
// R fails the STM turns on yrAux, so the Y line arrow must go to the R output.
var FLOWS = [
  ["fl00"],                  // 0  rMain  : L1 -> R
  ["fl11"],                  // 1  yMain  : L2 -> Y
  ["fl22"],                  // 2  bMain  : L3 -> B
  ["fl01"],                  // 3  ryAux  : L1 (R) -> Y output   (Y failed)
  ["fl10"],                  // 4  yrAux  : L2 (Y) -> R output   (R failed)
  ["fl12"],                  // 5  ybAux  : L2 (Y) -> B output   (B failed)
  ["fl21"],                  // 6  byAux  : L3 (B) -> Y output   (Y failed)
  ["fl02"],                  // 7  rbAux  : L1 (R) -> B output   (B failed)
  ["fl20"],                  // 8  brAux  : L3 (B) -> R output   (R failed)
  ["fl30", "fl31", "fl32"]   // 9  upsMain: UPS -> R, Y, B
];

// Flow line geometry: [id, source x, output x, lane, colour]. A line drops from its source
// bar (FLOW_Y0), runs across at its lane (units below the bar), then drops into the top of
// its output box (FLOW_Y1) - straight runs with softly rounded corners (FLOW_R).
// No mingling: each source's lines leave its bar 18 units apart (wider than the glow),
// ordered by destination, and they nest instead of crossing: lines to L1 / L3 turn at the
// upper lane, lines to L2 at the lower lane. Lines sharing a lane never run together
// (only one source feeds an output; a failed line feeds nothing).
// Light line colours; the balls use a slightly deeper shade so they stand out on the line.
var FLOW_COL  = ["#e53935", "#ffb300", "#1e88e5", "#43a047"];   // R, Y, B, INV
var FLOW_BALL = ["#b71c1c", "#e65100", "#0d47a1", "#1b5e20"];
var LANE_UP = 22, LANE_LO = 46;
var FLOW_PATHS = [
  ["fl00",  50,  50,       0, 0],   // R   -> L1 output (left, straight down)
  ["fl01",  68, 200, LANE_LO, 0],   // R   -> L2
  ["fl02",  86, 350, LANE_UP, 0],   // R   -> L3
  ["fl10", 132,  50, LANE_UP, 1],   // Y   -> L1
  ["fl11", 150, 200, LANE_LO, 1],   // Y   -> L2 output (centre)
  ["fl12", 168, 350, LANE_UP, 1],   // Y   -> L3
  ["fl20", 214,  50, LANE_UP, 2],   // B   -> L1
  ["fl21", 232, 200, LANE_LO, 2],   // B   -> L2
  ["fl22", 250, 350, LANE_UP, 2],   // B   -> L3 output (right)
  ["fl30", 314,  50, LANE_UP, 3],   // INV -> L1
  ["fl31", 332, 200, LANE_LO, 3],   // INV -> L2
  ["fl32", 350, 350,       0, 3]    // INV -> L3 (straight down)
];
var FLOW_Y0 = 218;   // source bars (under the supply boxes)
var FLOW_Y1 = 288;   // top of the output boxes: lines join the box, no arrow head
var FLOW_R  = 8;     // corner rounding (0 = sharp right angles)
var FLOW_BALLS = 3;    // balls per line, evenly spaced
var FLOW_SPEED = 40;   // ball speed in drawing units per second (lower = slower)

var FLOW_VB_W = 400;   // SVG viewBox width (the balls overlay is scaled from it)

// One line: the SVG path, plus a fine list of points along it (for the balls).
function flowGeom(xs, xo, laneOff) {
  var y0 = FLOW_Y0, y1 = FLOW_Y1;
  if (xs === xo) return { d: "M" + xs + " " + y0 + " V" + y1, poly: [[xs, y0], [xs, y1]] };
  var lane = y0 + laneOff, dir = xo > xs ? 1 : -1;
  var r = Math.min(FLOW_R, Math.abs(xo - xs) / 2, laneOff, y1 - lane);
  var d = "M" + xs + " " + y0 + " V" + (lane - r) +
          " Q" + xs + " " + lane + " " + (xs + dir * r) + " " + lane +
          " H" + (xo - dir * r) +
          " Q" + xo + " " + lane + " " + xo + " " + (lane + r) +
          " V" + y1;
  var poly = [[xs, y0], [xs, lane - r]];
  function quad(p0, c, p1) {
    for (var i = 1; i <= 8; i++) {
      var t = i / 8, u = 1 - t;
      poly.push([u * u * p0[0] + 2 * u * t * c[0] + t * t * p1[0],
                 u * u * p0[1] + 2 * u * t * c[1] + t * t * p1[1]]);
    }
  }
  quad([xs, lane - r], [xs, lane], [xs + dir * r, lane]);
  poly.push([xo - dir * r, lane]);
  quad([xo - dir * r, lane], [xo, lane], [xo, lane + r]);
  poly.push([xo, y1]);
  return { d: d, poly: poly };
}

// Points evenly spaced ALONG a polyline (by length), so the balls keep a steady speed.
function flowPoints(poly, count) {
  var acc = [0], N = poly.length - 1;
  for (var i = 1; i <= N; i++) {
    acc.push(acc[i - 1] + Math.hypot(poly[i][0] - poly[i - 1][0], poly[i][1] - poly[i - 1][1]));
  }
  var total = acc[N], pts = [], j = 0;
  for (var k = 0; k <= count; k++) {
    var want = total * k / count;
    while (j < N - 1 && acc[j + 1] < want) j++;
    var seg = acc[j + 1] - acc[j], f = seg ? (want - acc[j]) / seg : 0;
    pts.push([poly[j][0] + (poly[j + 1][0] - poly[j][0]) * f,
              poly[j][1] + (poly[j + 1][1] - poly[j][1]) * f]);
  }
  return { pts: pts, len: total };
}

// Lines are drawn in the SVG. The balls are small HTML dots in an overlay above it,
// moved with CSS transform keyframes: the phone's GPU moves them without repainting
// the diagram (SVG animateMotion repainted the whole SVG every frame = jerky on
// phones). Only the balls of lines that are ON exist in the page (drawFlows).
var flowCss = "", flowInfo = {};
function buildFlows() {
  var host = $("flows"), over = $("flowBalls");
  if (!host || !over) return;
  var NS = "http://www.w3.org/2000/svg";
  FLOW_PATHS.forEach(function (f) {
    var id = f[0], col = FLOW_COL[f[4]];
    var geo = flowGeom(f[1], f[2], f[3]), d = geo.d;
    var g = document.createElementNS(NS, "g");
    g.setAttribute("id", id); g.setAttribute("class", "flw off");
    [["fl-glow", d], ["fl", d]].forEach(function (p) {
      var e = document.createElementNS(NS, "path");
      e.setAttribute("class", p[0]); e.setAttribute("d", p[1]); e.setAttribute("stroke", col);
      g.appendChild(e);
    });
    host.appendChild(g);

    // Ball keyframes along this line (whole units, translate only = GPU friendly).
    var STOPS = 80;   // enough stops that the balls follow the rounded corners
    var fp = flowPoints(geo.poly, STOPS), kf = "@keyframes fb_" + id + "{";
    fp.pts.forEach(function (p, i) {
      kf += (i * 100 / STOPS).toFixed(2) + "%{transform:translate(" + p[0].toFixed(1) + "px," + p[1].toFixed(1) + "px)}";
    });
    flowCss += kf + "}";
    flowInfo[id] = { dur: Math.max(2.4, fp.len / FLOW_SPEED), col: FLOW_BALL[f[4]], on: false };
  });
  var st = document.createElement("style");
  st.textContent = flowCss;
  document.head.appendChild(st);

  fitFlowBalls();
  window.addEventListener("resize", fitFlowBalls);
}

// Scale the 400-unit balls overlay to the SVG's real width (only when it changed).
var flowFitW = 0;
function fitFlowBalls() {
  var wrap = $("flowWrap"), over = $("flowBalls");
  var w = wrap ? wrap.clientWidth : 0;   // 0 while the Home tab is hidden
  if (!w || w === flowFitW) return;
  flowFitW = w;
  over.style.transform = "scale(" + (w / FLOW_VB_W) + ")";
}
buildFlows();   // app.js is loaded with defer: the SVG is already in the page

function setFlowBalls(id, on) {
  var info = flowInfo[id], over = $("flowBalls");
  if (!info || !over || info.on === on) return;   // no change: keep the running animation
  info.on = on;
  var grp = $("fb_" + id);
  if (!on) { if (grp) grp.parentNode.removeChild(grp); return; }
  grp = document.createElement("div");
  grp.id = "fb_" + id;
  for (var n = 0; n < FLOW_BALLS; n++) {
    var b = document.createElement("i");
    b.className = "fb";
    b.style.background = info.col;
    b.style.animation = "fb_" + id + " " + info.dur.toFixed(2) + "s linear " +
                        (-info.dur * n / FLOW_BALLS).toFixed(2) + "s infinite";
    grp.appendChild(b);
  }
  over.appendChild(grp);
}

function drawFlows(rs) {
  fitFlowBalls();
  for (var b = 0; b < FLOWS.length; b++) {
    var on = !!((rs >> b) & 1);
    for (var k = 0; k < FLOWS[b].length; k++) {
      var el = $(FLOWS[b][k]);
      if (el) el.classList.toggle("off", !on);
      setFlowBalls(FLOWS[b][k], on);
    }
  }
}

// ---------- live data over WebSocket (port 81) ----------
// Readings, WiFi status and cloud status are pushed by the device (src/ws_events.cpp).
// There is NO /api/getReadings endpoint any more — do not bring back fetch polling for them.
// The event log and protection settings use the HTTP APIs (loadHomeLog / loadProtection).
var LIVE_STALE_MS = 8000;   // device pushes readings at least every 2 s
var live = { ws: null, retry: 1000, lastMsg: 0, timer: null };

function sessionId() {
  var m = document.cookie.match(/(?:^|;\s*)eviqsid=(\d+)/);
  return m ? m[1] : "";
}

function scheduleLive() {
  if (live.timer) return;
  live.timer = setTimeout(function () { live.timer = null; connectLive(); }, live.retry);
  live.retry = Math.min(live.retry * 2, 10000);
}

function dropLive() {
  var ws = live.ws;
  live.ws = null;
  if (ws) {
    ws.onopen = ws.onmessage = ws.onclose = ws.onerror = null;
    try { ws.close(); } catch (e) {}
  }
  scheduleLive();
}

function connectLive() {
  if (!sessionId()) { window.location.href = "/"; return; }
  var ws;
  try { ws = new WebSocket("ws://" + location.hostname + ":81/live?sid=" + sessionId()); }
  catch (e) { scheduleLive(); return; }
  live.ws = ws;
  ws.onopen = function () { live.retry = 1000; live.lastMsg = Date.now(); };
  ws.onmessage = function (e) {
    live.lastMsg = Date.now();
    var m;
    try { m = JSON.parse(e.data); } catch (x) { return; }
    onLiveMessage(m);
  };
  ws.onclose = function () { if (live.ws === ws) dropLive(); };
  ws.onerror = function () { if (live.ws === ws) dropLive(); };
}

function onLiveMessage(m) {
  switch (m.type) {
    case "readings": applyReadings(m); break;
    case "wifi":     applyWiFiStatus(m); break;
    case "cloud":    applyCloudStatus(m); break;
    case "auth":     window.location.href = "/"; break;   // session expired / logged out
  }
}

// A silently dead link (WiFi drop) never fires onclose quickly: detect staleness ourselves.
setInterval(function () {
  if (live.ws && live.ws.readyState === 1 && Date.now() - live.lastMsg > LIVE_STALE_MS) dropLive();
}, 2000);

// ---------- wifi status / header ----------
function setWifiIcon(mode, rssi) {
  ["wifi-e", "wifi-g", "wifi-w", "apIcon"].forEach(function (id) { $(id).style.display = "none"; });
  if (mode === "WIFI") {
    var id = rssi >= -60 ? "wifi-e" : (rssi >= -75 ? "wifi-g" : "wifi-w");
    $(id).style.display = "";
  } else {
    $("apIcon").style.display = "";
  }
}

function applyWiFiStatus(s) {
  $("switchNameText").textContent = s.deviceName;
  document.title = s.deviceName + " — Meter";
  if (!$("deviceName").value) $("deviceName").value = s.deviceName;
  if (!$("ssid").value && s.savedSSID) $("ssid").value = s.savedSSID;
  if (!ipFormFilled && s.prefIP !== undefined) {
    ipFormFilled = true;
    $("prefIP").value = s.prefIP || "";
    $("gwIP").value = s.gwIP || "";
    $("sbMask").value = s.sbMask || "";
    $("pDNS").value = s.pDNS || "";
    $("sDNS").value = s.sDNS || "";
    if (s.staticIP) toggleIpSettings(true);
  }

  $("apwifiName").textContent = s.ssid || "";
  setWifiIcon(s.mode, s.rssi);

  if (s.mode === "WIFI") {
    var sig = s.rssi >= -60 ? "Strong" : (s.rssi >= -75 ? "Good" : "Weak");
    $("connectionDetails").textContent = "Connected to \"" + s.ssid + "\" (signal: " + sig + ", " + s.rssi + " dBm).";
    $("wiFiDetails").textContent = "Open this page at  http://" + s.mdns + "  or  http://" + s.ip;
  } else {
    $("connectionDetails").textContent = "Running in Access Point mode (" + s.ssid + ").";
    $("wiFiDetails").textContent = "Enter your WiFi below to connect to your home network.";
  }
  if (s.mac) $("macDetails").textContent = "Device MAC address: " + s.mac;
  if (typeof s.apSecured === "boolean") showWarn("apWarnTitle", "apWarnText", !s.apSecured);
}

// Warning mark in a settings section title (+ its explanation inside the section),
// mirrored as one mark before the Home tab icon while any warning is active.
var WARNINGS = {
  battWarnTitle: { section: "device-time", text: "RTC coin battery is low - replace it" },
  apWarnTitle:   { section: "ap-password", text: "Access Point has no password" }
};
var activeWarn = {};
function showWarn(titleId, textId, on) {
  if ($(titleId)) $(titleId).style.display = on ? "" : "none";
  if ($(textId)) $(textId).style.display = on ? "" : "none";
  if (!!activeWarn[titleId] === on) return;
  activeWarn[titleId] = on;
  var list = [];
  for (var k in WARNINGS) if (activeWarn[k]) list.push(WARNINGS[k].text);
  var nav = $("navWarn");
  if (!nav) return;
  nav.style.display = list.length ? "" : "none";
  nav.title = list.length ? "Warning:\n- " + list.join("\n- ") + "\n(click to open Settings)" : "";
}

// Click on the Home tab warning: go to Settings with the warned sections open.
function openWarnings(e) {
  if (e) e.stopPropagation();   // don't also run the Home tab's own click
  showContent("menu-2");
  var first = null;
  for (var k in WARNINGS) {
    if (!activeWarn[k]) continue;
    var sec = document.querySelector('#menu-2 [data-section-id="' + WARNINGS[k].section + '"]');
    if (!sec) continue;
    if (!sec.classList.contains("expanded")) {
      var head = sec.querySelector(".collapsible-header");
      if (head) head.click();   // same path as a user click, so the state is saved
    }
    if (!first) first = sec;
  }
  if (first && first.scrollIntoView) first.scrollIntoView({ behavior: "smooth", block: "center" });
}

// ---------- settings dropdown sections ----------
// Click (or Enter/Space on) a section header to open/close it. Which sections are
// open is remembered in this browser only; it falls back to all closed.
var COLLAPSE_KEY = "aipcSettingsOpen";
function initCollapsibleSections() {
  var root = $("menu-2");
  if (!root) return;
  var open = {};
  try { open = JSON.parse(localStorage.getItem(COLLAPSE_KEY) || "{}") || {}; } catch (e) { open = {}; }

  var sections = root.querySelectorAll(".collapsible-section");
  Array.prototype.forEach.call(sections, function (sec) {
    var id = sec.getAttribute("data-section-id");
    var head = sec.querySelector(".collapsible-header");
    if (!head) return;
    head.setAttribute("role", "button");
    head.setAttribute("tabindex", "0");

    function set(isOpen) {
      sec.classList.toggle("expanded", isOpen);
      sec.classList.toggle("collapsed", !isOpen);
      head.setAttribute("aria-expanded", isOpen ? "true" : "false");
    }
    set(!!open[id]);

    function toggle(e) {
      // The "i" help icon and its tooltip sit in the header: don't toggle on them.
      if (e.target.closest(".hi") || e.target.closest(".ht")) return;
      var isOpen = !sec.classList.contains("expanded");
      set(isOpen);
      open[id] = isOpen;
      try { localStorage.setItem(COLLAPSE_KEY, JSON.stringify(open)); } catch (err) {}
    }
    head.addEventListener("click", toggle);
    head.addEventListener("keydown", function (e) {
      if (e.key === "Enter" || e.key === " ") { e.preventDefault(); toggle(e); }
    });
  });
}

// ---------- wifi scan ----------
function scanNetworks() {
  var box = $("scanList");
  box.textContent = "Scanning…";
  var attempts = 0;
  function poll() {
    fetch("/api/scanNetworks").then(guard)
      .then(function (r) { return r.json(); })
      .then(function (res) {
        if (res.status === "scanning" && attempts++ < 15) { setTimeout(poll, 1000); return; }
        if (!res.networks || !res.networks.length) { box.textContent = "No networks found."; return; }
        box.innerHTML = "";
        res.networks.forEach(function (n) {
          var a = document.createElement("a");
          a.href = "#";
          a.style.cssText = "display:block; padding:4px 0; color:#1565c0; text-decoration:none;";
          a.textContent = n.ssid + "  (" + n.rssi + " dBm)" + (n.secure ? " 🔒" : "");
          a.onclick = function (e) { e.preventDefault(); $("ssid").value = n.ssid; $("pass").focus(); };
          box.appendChild(a);
        });
      })
      .catch(function () { box.textContent = "Scan failed."; });
  }
  poll();
}

// ---------- settings actions ----------
function postWithPin(url, obj, msgId, okText, after) {
  var pin = window.prompt("Enter your device PIN to save changes:");
  if (pin === null) return;
  if (!/^\d{4}$/.test(pin)) { setMsg(msgId, "Enter your 4-digit PIN.", false); return; }
  obj.authPin = pin;
  setMsg(msgId, "Saving…", true);
  fetch(url, { method: "POST", headers: { "Content-Type": "application/json" }, body: JSON.stringify(obj) })
    .then(guard)
    .then(function (r) { return r.text().then(function (t) { setMsg(msgId, t || okText, r.ok); if (r.ok && after) after(); }); })
    .catch(function () { setMsg(msgId, "Request failed.", false); });
}

// ---------- optional fixed IP ("IP Settings") ----------
var ipFormFilled = false;   // fill the IP fields from the device once, never over user typing

function toggleIpSettings(show) {
  var box = $("ipSettings");
  var open = (show === undefined) ? box.style.display === "none" : show;
  box.style.display = open ? "" : "none";
  $("toggleIpSettings").innerHTML = "IP Settings (Optional) " + (open ? "&#9650;" : "&#9660;");
}

function isValidIPv4(s) {
  return /^(25[0-5]|2[0-4]\d|1\d\d|[1-9]?\d)(\.(25[0-5]|2[0-4]\d|1\d\d|[1-9]?\d)){3}$/.test(s);
}

function saveWifi() {
  var ssid = $("ssid").value.trim();
  if (!ssid) { setMsg("wifiMsg", "Enter a WiFi name.", false); return; }
  var body = { ssid: ssid, pass: $("pass").value };
  var ip = {
    prefIP: $("prefIP").value.trim(), gwIP: $("gwIP").value.trim(), sbMask: $("sbMask").value.trim(),
    pDNS: $("pDNS").value.trim(), sDNS: $("sDNS").value.trim()
  };
  if (ip.prefIP) {
    if (!isValidIPv4(ip.prefIP)) { setMsg("wifiMsg", "Invalid Preferred IP address.", false); return; }
    if (!isValidIPv4(ip.gwIP)) { setMsg("wifiMsg", "Enter a valid Gateway IP (your router's address).", false); return; }
    var opt = [["sbMask", "Subnet Mask"], ["pDNS", "Primary DNS"], ["sDNS", "Secondary DNS"]];
    for (var i = 0; i < opt.length; i++) {
      var v = ip[opt[i][0]];
      if (v && !isValidIPv4(v)) { setMsg("wifiMsg", "Invalid " + opt[i][1] + ".", false); return; }
    }
  }
  Object.assign(body, ip);   // empty prefIP = automatic IP (DHCP)
  postWithPin("/api/setWiFi", body, "wifiMsg", "Saved.");
}
function saveName() {
  var name = $("deviceName").value.trim();
  if (name.length < 4) { setMsg("nameMsg", "Name must be 4–20 characters.", false); return; }
  postWithPin("/api/setDeviceName", { name: name }, "nameMsg", "Saved.");
}
function saveApPass() {
  var p = $("APPass").value;
  if (p.length > 0 && p.length < 8) { setMsg("apMsg", "AP password must be ≥ 8 characters (or blank).", false); return; }
  postWithPin("/api/setAPPassword", { pass: p }, "apMsg", "Saved. Restart to apply.");
}
function savePin() {
  var pin = $("devicePin").value;
  if (!/^\d{4}$/.test(pin)) { setMsg("pinMsg", "New PIN must be 4 digits.", false); return; }
  postWithPin("/api/setPin", { pin: pin }, "pinMsg", "PIN updated.");
}
function disconnectWifi() {
  if (!confirm("Forget the saved WiFi and switch to Access Point mode?")) return;
  postWithPin("/api/disableWiFi", {}, "wifiMsg", "Disconnected.", function () {
    $("ssid").value = "";
    ["prefIP", "gwIP", "sbMask", "pDNS", "sDNS"].forEach(function (id) { $(id).value = ""; });
    toggleIpSettings(false);
  });
}
function resetEnergy() {
  if (!confirm("Reset the cumulative energy of all phases to 0? This cannot be undone.")) return;
  postWithPin("/api/resetEnergy", {}, "energyMsg", "Cumulative energy reset to 0.");
}
function clearLogsSettings() {
  if (!confirm("Clear all event logs? This cannot be undone.")) return;
  postWithPin("/api/clearLogs", {}, "energyMsg", "Logs cleared.", function () {
    if (typeof loadHomeLog === "function") loadHomeLog();
  });
}
function restartDevice() {
  if (!confirm("Restart the device now?")) return;
  postWithPin("/api/restart", {}, "restartMsg", "Restarting…", function () {
    setMsg("restartMsg", "Restarting… the page reloads in about 15 seconds.", true);
    setTimeout(function () { window.location.href = "/"; }, 15000);
  });
}
function logout() {
  var pin = window.prompt("Enter your device PIN to log out:");
  if (pin === null) return;
  if (!/^\d{4}$/.test(pin)) { alert("Enter your 4-digit PIN."); return; }
  fetch("/api/logout", {
    method: "POST", headers: { "Content-Type": "application/json" }, body: JSON.stringify({ authPin: pin })
  }).then(function (r) {
    if (r.ok) { window.location.href = "/"; }
    else { r.text().then(function (t) { alert(t || "Incorrect PIN."); }); }
  }).catch(function () { alert("Request failed."); });
}

// ---------- cloud (MQTT) ----------
function applyCloudStatus(c) {
  $("cloudStatusText").textContent = c.message || "—";
  if (c.configured) {
    $("cloudEmailDiv").style.display = "none";
    $("cloudStatusDiv").style.display = "block";
    if (c.email && !$("clEmail").value) $("clEmail").value = c.email;
  } else {
    $("cloudEmailDiv").style.display = "block";
    $("cloudStatusDiv").style.display = "none";
  }
}

// Status updates after these actions arrive by themselves over the WebSocket.
function connectCloud() {
  var email = $("clEmail").value.trim();
  if (email.length < 5 || email.indexOf("@") < 0) { setMsg("cloudMsg", "Enter a valid email.", false); return; }
  postWithPin("/api/connectCloud", { email: email }, "cloudMsg", "Registering…");
}

function disconnectCloud() {
  if (!confirm("Disconnect this device from the EVIQtech cloud?")) return;
  postWithPin("/api/pauseCloud", { operation: "disconnect" }, "cloudMsg", "Disconnected.");
}

// ---------- output voltage on a failed phase ----------
// When a phase input is off, the STM feeds that phase's output through an aux relay
// from another phase. relayStatus (d.rs) bits from the STM frame:
//   3 = R->Y aux, 4 = Y->R aux, 5 = Y->B aux, 6 = B->Y aux, 7 = R->B aux, 8 = B->R aux.
// Feeders per phase box (1 = L1/R, 2 = L2/Y, 3 = L3/B): [relay bit, source phase].
var PHASE_OFF_V = 100;   // below this the input is treated as off (0 V or noise)
var OUT_FEEDERS = {
  1: [[4, 2], [8, 3]],   // R output fed from Y or B
  2: [[3, 1], [6, 3]],   // Y output fed from R or B
  3: [[7, 1], [5, 2]]    // B output fed from R or Y
};
var PHASE_LETTER = { 1: "R", 2: "Y", 3: "B", 4: "INV" };
var UPS_MAIN_BIT = 9;    // all phases down -> STM turns the UPS main relay ON, inverter feeds R, Y and B
function updateOutputVoltage(d) {
  var rs = Number(d.rs) || 0;
  var upsOn = (rs >> UPS_MAIN_BIT) & 1;
  for (var ph = 1; ph <= 3; ph++) {
    var cell = $("out" + ph);
    if (!cell) continue;
    var src = 0;
    if (upsOn) {
      src = 4;             // inverter output (v4) on every phase
    } else {
      var f = OUT_FEEDERS[ph];
      for (var k = 0; k < f.length; k++) {
        if ((rs >> f[k][0]) & 1) { src = f[k][1]; break; }
      }
    }
    var inputOff = Number(d["v" + ph]) < PHASE_OFF_V;
    var show = inputOff || src !== 0;   // only appears while this phase is down / switched over
    cell.classList.toggle("show", show);
    if (!show) continue;
    cell.querySelector(".pl").textContent = src ? ("Output (from " + PHASE_LETTER[src] + ")") : "Output (no source)";
    cell.querySelector(".pv").textContent = src ? n1(d["v" + src]) : "0";
  }
}

// ---------- protection ----------
var protLoaded = false;
function fillProt(i, p) {
  $("protEn" + i).checked = !!p.en;
  $("protHv" + i).value = p.hv;
  $("protLv" + i).value = p.lv;
  $("protHi" + i).value = p.hi;
  if ($("protHp" + i) && p.hp !== undefined) $("protHp" + i).value = p.hp;   // UPS only
}
function updProtStatus(i, p) {
  $("protLiveV" + i).textContent = Number(p.v).toFixed(1);
  $("protLiveI" + i).textContent = Number(p.i).toFixed(2);
  if ($("protLiveP" + i) && p.p !== undefined) $("protLiveP" + i).textContent = Number(p.p).toFixed(1);
  var s = $("protStat" + i);
  s.textContent = p.status;
  s.style.color = (p.status === "OK") ? "#1b7a4b"
                : (p.status === "off" || p.status === "—") ? "#999" : "#d32f2f";
}
var protBusy = false;
function loadProtection() {
  if (protBusy) return;
  protBusy = true;
  fetch("/api/getProtection").then(guard)
    .then(function (r) { return r.json(); })
    .then(function (res) {
      var ph = res.phases || [];
      for (var k = 0; k < ph.length; k++) {
        var i = k + 1;
        if (!$("protEn" + i)) continue;   // no box for this phase on the page
        if (!protLoaded) fillProt(i, ph[k]);   // don't clobber edits after first load
        updProtStatus(i, ph[k]);
      }
      if (res.hl) {
        if (!protLoaded) {
          $("hlEn").checked = !!res.hl.en;
          $("hlCap").value = res.hl.cap;
          $("hlSs").value = res.hl.ss;
          hlPick(res.hl.name || "", res.hl.ip || "");
          hlShow();
        }
        hlPinSet = !!res.hl.pinSet;
        $("hlPin").placeholder = hlPinSet ? "saved (leave empty to keep)" : "4 digits";
        hlStatus(res.hl);
      }
      protLoaded = true;
    })
    .catch(function () {})
    .then(function () { protBusy = false; });
}
// Auto-hiding toast (bottom-center). ok=true -> green, false -> red. Hides after 5 s.
function showToast(text, ok) {
  var t = $("toast");
  if (!t) { t = document.createElement("div"); t.id = "toast"; document.body.appendChild(t); }
  t.textContent = text;
  t.style.cssText = "position:fixed; left:50%; bottom:24px; transform:translateX(-50%);"
    + "background:" + (ok ? "#2e7d32" : "#d32f2f") + "; color:#fff; padding:11px 20px;"
    + "border-radius:8px; font-size:.85rem; max-width:90%; text-align:center; z-index:9999;"
    + "box-shadow:0 3px 10px rgba(0,0,0,.28); opacity:1; transition:opacity .4s;";
  t.style.display = "block";
  clearTimeout(t._timer);
  t._timer = setTimeout(function () {
    t.style.opacity = "0";
    setTimeout(function () { t.style.display = "none"; }, 400);
  }, 5000);   // disappears after 5 seconds
}

// Heavy load management via SuperSmart: the fields show only when enabled.
var hlPinSet = false;   // a SuperSmart PIN is already saved in AIPC
function hlShow() { $("hlFields").style.display = $("hlEn").checked ? "" : "none"; }

// Live line under the fields, e.g. "Now 2.4 kW · SuperSmart: ALLOWED · sent 12 s ago ✓"
function hlStatus(h) {
  if (!h.en) { $("hlStat").textContent = "—"; return; }
  var t = "Now " + (h.totalW / 1000).toFixed(2) + " kW · SuperSmart: " + (h.allow ? "ALLOWED" : "BLOCKED");
  if (h.link === "ok") t += " · sent " + h.sentAgo + " s ago ✓";
  else if (h.link === "fail") t += " · SuperSmart not reachable (code " + h.code + ") - press Scan to check its IP";
  $("hlStat").textContent = t;
  $("hlStat").style.color = (h.link === "fail") ? "#d32f2f" : (h.allow ? "#1b7a4b" : "#e65100");
}

// ---- Scan: AIPC lists the EVIQtech devices on the same router, user picks one ----
var hlChosen = { name: "", ip: "" };   // the SuperSmart picked from the list

function hlPick(name, ip) {
  hlChosen = { name: name, ip: ip };
  $("hlSel").textContent = ip ? (name ? name + " (" + ip + ")" : ip) : "none";
}

function hlScan() {
  var btn = $("hlScanBtn"), box = $("hlList");
  btn.disabled = true;
  box.textContent = "Scanning the network…";
  fetch("/api/scanEviqtech").then(guard)
    .then(function (r) { return r.json(); })
    .then(function (res) {
      var list = res.devices || [];
      box.textContent = "";
      if (!list.length) { box.textContent = "No EVIQtech device found. Is SuperSmart on the same WiFi?"; return; }
      list.forEach(function (d) {
        var b = document.createElement("button");   // one button per device found
        b.type = "button";
        b.className = "cn button";
        b.style.margin = "3px 6px 3px 0";
        b.textContent = d.name + "  (" + d.ip + ")";   // textContent: names come from the network
        b.onclick = function () { hlPick(d.name, d.ip); box.textContent = ""; };
        box.appendChild(b);
      });
    })
    .catch(function () { box.textContent = "Scan failed."; })
    .then(function () { btn.disabled = false; });
}

function saveProtection() {
  var hl = {
    en: $("hlEn").checked, cap: parseInt($("hlCap").value, 10), ss: parseInt($("hlSs").value, 10),
    ip: hlChosen.ip, name: hlChosen.name, pin: $("hlPin").value.trim()
  };
  if (hl.en) {
    if (isNaN(hl.cap) || hl.cap < 1 || hl.cap > 20000 || isNaN(hl.ss) || hl.ss < 1 || hl.ss > 20000) {
      showToast("Heavy load: enter both powers in watts (1–20000 W).", false); return;
    }
    if (hl.ss >= hl.cap) {
      showToast("Heavy load: SuperSmart load must be less than the maximum power capacity.", false); return;
    }
    if (!hl.ip) { showToast("Heavy load: press Scan and choose your SuperSmart.", false); return; }
    if (hl.pin ? !/^\d{4}$/.test(hl.pin) : !hlPinSet) {
      showToast("Heavy load: enter the 4-digit SuperSmart PIN.", false); return;
    }
  }
  var phases = [];
  for (var i = 1; i <= 4; i++) {   // L1, L2, L3, Inverter
    var ph = {
      en: $("protEn" + i).checked,
      hv: parseFloat($("protHv" + i).value),
      lv: parseFloat($("protLv" + i).value),
      hi: parseFloat($("protHi" + i).value)
    };
    if (i === 4) ph.hp = parseFloat($("protHp4").value);   // UPS power limit
    phases.push(ph);
  }
  // Validate only the phases the user enabled. Any failure warns via toast (5 s) and stops.
  for (var j = 0; j < phases.length; j++) {
    var p = phases[j], L = (j === 3) ? "Inverter" : "L" + (j + 1);
    if (!p.en) continue;
    if (isNaN(p.hv) || isNaN(p.lv) || isNaN(p.hi)) {
      showToast(L + ": please fill High Voltage, Low Voltage and Overload Current.", false); return;
    }
    if (p.lv < 150 || p.lv > 250) {
      showToast(L + ": Low Voltage must be between 150 and 250 V.", false); return;
    }
    if (p.hv < 200 || p.hv > 290) {
      showToast(L + ": High Voltage must be between 200 and 290 V.", false); return;
    }
    if (p.hv <= p.lv) {
      showToast(L + ": High Voltage must be higher than Low Voltage.", false); return;
    }
    if (p.hi < 0.01 || p.hi > 50) {
      showToast(L + ": Overload Current must be between 0.01 and 50 A.", false); return;
    }
    if (j === 3 && (isNaN(p.hp) || p.hp < 1 || p.hp > 10000)) {
      showToast(L + ": Power Limit must be between 1 and 10000 W.", false); return;
    }
  }

  var pin = window.prompt("Enter your device PIN to save changes:");
  if (pin === null) return;
  if (!/^\d{4}$/.test(pin)) { showToast("Enter your 4-digit PIN.", false); return; }
  fetch("/api/setProtection", {
    method: "POST", headers: { "Content-Type": "application/json" },
    body: JSON.stringify({ phases: phases, hl: hl, authPin: pin })
  }).then(guard)
    .then(function (r) { return r.text().then(function (t) {
      showToast(t || (r.ok ? "Protection settings saved." : "Save failed."), r.ok);
      if (r.ok) { $("hlPin").value = ""; loadProtection(); }
    }); })
    .catch(function () { showToast("Request failed.", false); });
}

// ---------- firmware OTA ----------
function firmwareUpdate(e) {
  e.preventDefault();
  var f = $("firmware").files[0];
  if (!f) { setMsg("otaMsg", "Choose a .bin file.", false); return false; }
  var pin = window.prompt("Enter your device PIN to update the firmware:");
  if (pin === null) return false;
  if (!/^\d{4}$/.test(pin)) { setMsg("otaMsg", "Enter your 4-digit PIN.", false); return false; }
  setMsg("otaMsg", "Uploading… do not power off.", true);
  var fd = new FormData();
  fd.append("firmware", f);
  fetch("/updateSystem?authPin=" + encodeURIComponent(pin), { method: "POST", body: fd })
    .then(guard)
    .then(function (r) { return r.text().then(function (t) {
      if (r.ok) {
        setMsg("otaMsg", "Update complete. Rebooting…", true);
        setTimeout(function () { window.location.href = "/"; }, 12000);
      } else { setMsg("otaMsg", t || "Update failed.", false); }
    }); })
    .catch(function () { setMsg("otaMsg", "Upload failed.", false); });
  return false;
}

// ---------- STM32 front-end OTA ----------
// One button does both stages with one PIN: push the image to the front-end
// (staged in its bank 2), then install it (bootloader copies bank 2 over the
// application and restarts). Only the STM32 restarts, not the ESP.
// Version in a file name: "AIPC_STM_v1.0.1.bin", "firmware_v1.16.4.241_2026-09-17.bin"
// -> "1.0.1" / "1.16.4" (first a.b.c). null if none, or minor / patch > 99 (the main
// module packs its version as major*10000 + minor*100 + patch). Same rule as the ESP.
function fwVerFromName(s) {
  var m = /(^|[^0-9])(\d+)\.(\d+)\.(\d+)/.exec(s || "");
  if (!m) return null;
  var a = +m[2], b = +m[3], c = +m[4];
  if (b > 99 || c > 99) return null;
  return a + "." + b + "." + c;
}

function stmStatus() {
  return fetch("/api/getSTM32OtaStatus").then(guard).then(function (r) { return r.json(); });
}

function stm32Update(e) {
  e.preventDefault();
  var f = $("stmFirmware").files[0];
  if (!f) { setMsg("stmOtaMsg", "Choose a .bin file.", false); return false; }
  stmStatus().then(function (st) {
    var cur = st.version || "", fileVer = fwVerFromName(f.name);
    // Same version: refuse here (the device refuses it too).
    if (cur && fileVer && fileVer === cur) {
      setMsg("stmOtaMsg", "The main module is already running v" + cur + " - this file (" + f.name +
             ") has the same version. Nothing to update.", false);
      return;
    }
    var info = "";
    if (fileVer) info += "\n\nFile version: v" + fileVer;
    if (cur) info += (fileVer ? "\n" : "\n\n") + "Running now: v" + cur;
    if (!fileVer) info += "\n(The file name has no version - it is checked after the install.)";
    if (fileVer && cur && stmVerNum(fileVer) < stmVerNum(cur)) info += "\n\nNOTE: this is an OLDER version.";
    if (!window.confirm("Update the main module firmware?" + info +
        "\n\nMetering stops while it is flashed and restarted. Do not power off.")) return;
    var pin = window.prompt("Enter your device PIN to update the main module:");
    if (pin === null) return;
    if (!/^\d{4}$/.test(pin)) { setMsg("stmOtaMsg", "Enter your 4-digit PIN.", false); return; }
    stmSendAndInstall(f, pin, st.versionSeq || 0, cur, fileVer);
  }).catch(function () { setMsg("stmOtaMsg", "Could not read the main module status.", false); });
  return false;
}

function stmVerNum(v) { var p = String(v).split("."); return (+p[0]) * 10000 + (+p[1]) * 100 + (+p[2]); }

function stmSendAndInstall(f, pin, seqBefore, verBefore, fileVer) {
  var q = "?authPin=" + encodeURIComponent(pin);
  setMsg("stmOtaMsg", "Step 1/2: sending firmware to the main module… this can take a minute.", true);
  var fd = new FormData();
  fd.append("firmware", f);
  fetch("/updateSTM32" + q, { method: "POST", body: fd })
    .then(guard)
    .then(function (r) { return r.text().then(function (t) {
      if (!r.ok) { setMsg("stmOtaMsg", t || "Sending to the main module failed.", false); return; }
      setMsg("stmOtaMsg", "Step 2/2: installing… the main module is restarting.", true);
      return fetch("/applySTM32" + q, { method: "POST" })
        .then(guard)
        .then(function (r2) { return r2.text().then(function (t2) {
          if (r2.ok) stmCheckVersion(seqBefore, verBefore, fileVer);
          else setMsg("stmOtaMsg", t2 || "Install failed.", false);
        }); }, function () { setMsg("stmOtaMsg", "Install request failed.", false); });
    }); })
    .catch(function () { setMsg("stmOtaMsg", "Upload failed.", false); });
}

// After the install: the main module sends an event frame with its version when it
// starts. Wait for it (up to ~30 s) and say what it runs now.
function stmCheckVersion(seqBefore, verBefore, fileVer) {
  var tries = 0;
  setMsg("stmOtaMsg", "Installed. Waiting for the main module to report its version…", true);
  (function poll() {
    stmStatus().then(function (st) {
      var now = st.version || "";
      if (now && st.versionSeq !== seqBefore) {
        var was = verBefore && verBefore !== now ? " (was v" + verBefore + ")" : "";
        if (verBefore && now === verBefore) {
          setMsg("stmOtaMsg", "Installed, but the main module still reports v" + now +
                 " - the same version as before" + (fileVer ? " (the file name says v" + fileVer + ")" : "") +
                 ". Check the version compiled into the main module firmware.", false);
        } else if (fileVer && now !== fileVer) {
          setMsg("stmOtaMsg", "Main module now reports v" + now + was + ", but the file name says v" +
                 fileVer + ".", false);
        } else {
          setMsg("stmOtaMsg", "Update complete. Main module now runs v" + now + was + ".", true);
        }
        return;
      }
      if (++tries >= 20) {
        setMsg("stmOtaMsg", "Update complete. Main module restarted, but it did not report a version " +
               "(older main module firmware?).", true);
        return;
      }
      setTimeout(poll, 1500);
    }).catch(function () { if (++tries < 20) setTimeout(poll, 1500); });
  })();
}

// ---------- event log ----------
// Codes match event_log.h (MeterEvent).
var EV_MSG = {
  0: "WiFi module restarted",
  1: "R switched", 2: "Y switched", 3: "B switched",
  4: "Y -> R switched", 5: "B -> R switched", 6: "R -> Y switched",
  7: "B -> Y switched", 8: "R -> B switched", 9: "Y -> B switched",
  10: "R phase overload: R main load switched OFF", 11: "Y phase overload: Y main load switched OFF", 12: "B phase overload: B main load switched OFF",
  13: "Main module restarted",
  14: "UPS switched", 15: "UPS charge-In switched", 16: "Inverter overload: inverter tripped",
  17: "Inverter over power: inverter tripped",
  18: "R phase overload: load reduced, Y switchover tripped", 19: "R phase overload: load reduced, B switchover tripped", 20: "Y phase overload: load reduced, R switchover tripped",
  21: "Y phase overload: load reduced, B switchover tripped", 22: "B phase overload: load reduced, Y switchover tripped", 23: "B phase overload: load reduced, R switchover tripped",
  24: "Changeover not possible", 25: "Inverter cannot take load",
  26: "Overload fault cleared"
};
// ESP8266 reset reason codes (event_log.cpp resetReasonName()).
var RESET_MSG = {
  0: "Power on", 1: "Hardware watchdog", 2: "Exception", 3: "Software watchdog",
  4: "Software restart", 5: "Wake from deep sleep", 6: "External reset"
};

var MONTHS = ["Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"];
function p2(n) { return (n < 10 ? "0" : "") + n; }
// The device stores a "local epoch" (local wall-clock encoded as UTC), so format
// with UTC getters to avoid the browser shifting it again.
function fmtTs(ts) {
  if (!ts) return "—";
  var d = new Date(ts * 1000);
  var date = p2(d.getUTCDate()) + " " + MONTHS[d.getUTCMonth()] + " " + d.getUTCFullYear();
  var h = d.getUTCHours(), ap = h >= 12 ? "pm" : "am", h12 = (h % 12) || 12;
  var time = h12 + ":" + p2(d.getUTCMinutes()) + ":" + p2(d.getUTCSeconds()) + " " + ap;
  return date + "<br>" + time;
}

function renderLogTable(logs, limit) {
  var n = limit ? Math.min(limit, logs.length) : logs.length;
  var html = '<table style="width:100%; border-collapse:collapse; table-layout:fixed;">';
  for (var i = 0; i < n; i++) {
    var e = logs[i];
    var msg = EV_MSG[e.ev] || ("Event " + e.ev);
    if (e.ev === 0) {
      var reason = RESET_MSG[e.rc] || "Unknown";
      msg += '<br><span style="color:#999;">' + reason + '</span>';
    } else if ((e.ev >= 1 && e.ev <= 9) || e.ev === 14 || e.ev === 15) {
      msg += e.rc ? ' — ON' : ' — OFF';
    } else if ((e.ev >= 10 && e.ev <= 12) || (e.ev >= 16 && e.ev <= 23)) {
      if (!e.rc) msg = EV_MSG[26];   // per-bit "cleared" rows from older firmware
    } else if (e.ev === 24 || e.ev === 25) {
      msg += e.rc ? ' — alert' : ' — cleared';
    }
    html += '<tr style="border-bottom:1px solid #eee;">' +
      '<td style="width:38%; padding:5px 6px; white-space:nowrap; vertical-align:top; color:#555;">' + fmtTs(e.ts) + '</td>' +
      '<td style="padding:5px 6px; vertical-align:top;">' + msg + '</td></tr>';
  }
  html += "</table>";
  return html;
}

// Home tab shows the newest HOME_LOG_N events through the paged API: one small
// reply (~3 KB) instead of the old 150-record one, which could fail on the ESP
// right after login while the page, WebSocket and protection load at the same time.
// A failed load is retried quickly and says so, instead of leaving "—" forever.
var HOME_LOG_N = 50;
var logBusy = false, logRetry = null, logLoadedOnce = false;
function loadHomeLog() {
  var box = $("homeLog");
  if (!box || logBusy) return;
  logBusy = true;
  if (logRetry) { clearTimeout(logRetry); logRetry = null; }
  fetch("/api/getLogs?page=0&size=" + HOME_LOG_N, { cache: "no-store" }).then(guard)
    .then(function (r) { if (!r.ok) throw new Error("http " + r.status); return r.json(); })
    .then(function (res) {
      var logs = res.logs || [];
      box.innerHTML = logs.length ? renderLogTable(logs, 0) : "No events logged yet.";
      logLoadedOnce = true;
    })
    .catch(function (err) {
      if (err && err.message === "unauth") return;
      // Keep the last good table; only replace the "—" placeholder.
      if (!logLoadedOnce) box.textContent = "Loading events… (retrying)";
      logRetry = setTimeout(loadHomeLog, 2000);
    })
    .then(function () { logBusy = false; });
}

function tabVisible(id) { var el = $(id); return !!el && el.style.display !== "none"; }

// ---------- boot ----------
window.addEventListener("load", function () {
  showContent("menu-1");
  initCollapsibleSections();
  connectLive();     // readings + WiFi/cloud status pushed over the WebSocket
  loadHomeLog();     // log + protection over the HTTP API
  // Protection is only shown on its own tab (which reloads it on open), so don't
  // compete with the log request in the busy first second after login.
  setTimeout(loadProtection, 1500);
  // Refresh only the tab being looked at, so the device isn't loaded needlessly.
  setInterval(function () { if (tabVisible("menu-1")) loadHomeLog(); }, 10000);
  setInterval(function () { if (tabVisible("menu-3")) loadProtection(); }, 3000);
});

// ---------------------------------------------------------------------------
// "i" help icons (every page section and the protection boxes).
// The yellow box keeps its place under the icon, but opens on a
// tap / click / Enter and closes on a second tap, a tap outside it, or Esc.
// Hover/focus is not used here: on a phone the tall inverter box flickered while
// scrolling and, once closed, would not open again (the icon kept the focus).
// ---------------------------------------------------------------------------
(function () {
  function closeAll() {
    var open = document.querySelectorAll(".ht.open");
    for (var i = 0; i < open.length; i++) open[i].classList.remove("open");
  }

  function toggle(icon) {
    var tip = icon.nextElementSibling;
    if (!tip) return;
    var wasOpen = tip.classList.contains("open");
    closeAll();
    if (!wasOpen) tip.classList.add("open");
  }

  document.addEventListener("click", function (e) {
    var t = e.target;
    if (!t || !t.closest) return;
    var icon = t.closest(".hi");
    if (icon) { e.preventDefault(); toggle(icon); return; }
    if (!t.closest(".ht")) closeAll();   // tap outside
  });

  document.addEventListener("keydown", function (e) {
    if (e.key === "Escape") { closeAll(); return; }
    if (e.key === "Enter" && e.target && e.target.matches && e.target.matches(".hi")) {
      e.preventDefault();
      toggle(e.target);
    }
  });
})();
