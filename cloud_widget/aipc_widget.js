// AIPC Monitor — ThingsBoard "Latest values" widget.
// Mirrors the device TFT screen (L1/L2/L3 tiles + INV strip) and shows the event log
// decoded from the evFlag / evPrev / evTime telemetry, plus the device "log" lines.
//
// Datasource keys (timeseries): v1 v2 v3 v4  i1 i2 i3 i4  p1 p2 p3 p4  c1 c2 c3 c4  evFlag  log

var W = {};

var BATT_LOW_V = 1.5;                  // RTC coin battery warning (same as the local web page)
var LIVE_MS = 60000;                   // no new data for 1 minute -> device OFFLINE (values 0)
var HISTORY_MS = 30 * 24 * 3600 * 1000; // logs: last 30 days
var EV_LIMIT = 100;                     // newest event frames fetched
var LOG_LIMIT = 100;                    // newest log lines fetched

var LINE = ['L1', 'L2', 'L3', 'INV'];
var LCLS = ['r', 'y', 'b', 'inv'];

// evFlag bit -> text (same table as the firmware / web log page)
var EV_TXT = {
    0: 'R switched', 1: 'Y switched', 2: 'B switched',
    3: 'Y -> R switched', 4: 'B -> R switched', 5: 'R -> Y switched',
    6: 'B -> Y switched', 7: 'R -> B switched', 8: 'Y -> B switched',
    9: 'UPS switched', 10: 'UPS charge-In switched',
    11: 'R phase overload: R main load switched OFF',
    12: 'R phase overload: load reduced, Y switchover tripped',
    13: 'R phase overload: load reduced, B switchover tripped',
    14: 'Y phase overload: Y main load switched OFF',
    15: 'Y phase overload: load reduced, R switchover tripped',
    16: 'Y phase overload: load reduced, B switchover tripped',
    17: 'B phase overload: B main load switched OFF',
    18: 'B phase overload: load reduced, Y switchover tripped',
    19: 'B phase overload: load reduced, R switchover tripped',
    20: 'Inverter overload: inverter tripped',
    21: 'Inverter over power: inverter tripped',
    22: 'Changeover not possible',
    23: 'Inverter cannot take load'
};
var TXT_OL_CLEARED = 'Overload fault cleared';
var TXT_STM_RESTART = 'Main module restarted';
var BIT_RESTART = 31;

// Changeover relays: which line feeds each output (xy = line x feeds output y).
var AUX_FEED = [
    [{ bit: 3, src: 1 }, { bit: 4, src: 2 }],   // L1 output: Y-R, B-R
    [{ bit: 5, src: 0 }, { bit: 6, src: 2 }],   // L2 output: R-Y, B-Y
    [{ bit: 7, src: 0 }, { bit: 8, src: 1 }]    // L3 output: R-B, Y-B
];
var BIT_UPS_MAIN = 9;
// Tile alarm text targets (aux bit 1 / bit 2 of each line's 3 overload bits)
var AUX_TO = [['L2', 'L3'], ['L1', 'L3'], ['L2', 'L1']];

// ---- bit helpers (flags go up to bit 31, so avoid signed 32-bit operators) ----
function bit(f, b) { return Math.floor(f / Math.pow(2, b)) % 2 === 1; }
function field(f, lo, n) { return Math.floor(f / Math.pow(2, lo)) % Math.pow(2, n); }
var OL_LO = 11, OL_N = 11;   // overload / over-power bits 11..21

// ---- formatting ----
var MONTHS = ['Jan', 'Feb', 'Mar', 'Apr', 'May', 'Jun', 'Jul', 'Aug', 'Sep', 'Oct', 'Nov', 'Dec'];
function p2(n) { return (n < 10 ? '0' : '') + n; }
function fmtParts(d, utc) {
    var g = utc ? ['getUTCDate', 'getUTCMonth', 'getUTCFullYear', 'getUTCHours', 'getUTCMinutes', 'getUTCSeconds']
                : ['getDate', 'getMonth', 'getFullYear', 'getHours', 'getMinutes', 'getSeconds'];
    var h = d[g[3]](), ap = h >= 12 ? 'pm' : 'am';
    return p2(d[g[0]]()) + ' ' + MONTHS[d[g[1]]()] + ' ' + d[g[2]]() + '  ' +
        ((h % 12) || 12) + ':' + p2(d[g[4]]()) + ':' + p2(d[g[5]]()) + ' ' + ap;
}
// Event time: evTime is the device's IST wall-clock encoded as UTC (same as the web page).
function fmtEvTime(rec) {
    if (rec.time > 1700000000) return fmtParts(new Date(rec.time * 1000), true);
    return fmtParts(new Date(rec.ts), false);
}
function num(v, dec) { return (v === null || v === undefined || isNaN(v)) ? '--' : Number(v).toFixed(dec); }
function esc(s) {
    return String(s).replace(/[&<>"']/g, function (c) {
        return { '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', "'": '&#39;' }[c];
    });
}

// ---- latest values ----
// 1. the widget's datasource (ctx.data, or ctx.latestData when the keys were added as
//    "latest data keys" of a time-series widget);
// 2. otherwise the newest values fetched over REST (W.rest), polled every 10 s, so the
//    widget works even if the keys were added with the wrong type (e.g. as attributes).
function fromList(list, name) {
    list = list || [];
    var dev = deviceRef();
    for (var k = 0; k < list.length; k++) {
        var d = list[k];
        // Alias with several devices: only the selected device's data.
        if (dev && d && d.datasource && d.datasource.entityId && d.datasource.entityId !== dev.id) continue;
        if (d && d.dataKey && d.dataKey.name === name && d.data && d.data.length) {
            var last = d.data[d.data.length - 1];
            // A key with no stored value comes as [0, ""]: that is "no data", not a reading.
            if (!last[0] || last[1] === '' || last[1] === null || last[1] === undefined) continue;
            return { ts: last[0], val: last[1] };
        }
    }
    return null;
}
function fromDatasource(name) {
    return fromList(self.ctx.data, name) || fromList(self.ctx.latestData, name);
}
function latest(name) {
    var l = fromDatasource(name);
    var r = W.rest && W.rest[name];
    if (l && r) return r.ts > l.ts ? r : l;
    return l || r || null;
}

var REST_KEYS = 'v1,v2,v3,v4,i1,i2,i3,i4,p1,p2,p3,p4,c1,c2,c3,c4,batt,evFlag,log';
var POLL_MS = 10000;
// Newest point of each key, read from the time-series HISTORY (limit 1 per key, newest
// first). This works even when the server's rule chain does not save "latest" values
// (Save time series node with latest persistence skipped), where the datasource and the
// latest-values API both return nothing but charts still work.
function pollLatest() {
    if (W.pollBusy || fromDatasource('v1')) return;   // datasource works: no polling needed
    var dev = deviceRef();
    if (!dev) return;
    W.pollBusy = true;
    var now = Date.now();
    var reqId = dev.id;
    var url = '/api/plugins/telemetry/' + dev.type + '/' + dev.id + '/values/timeseries?keys=' + REST_KEYS +
        // Whole time range (1970 .. +1 year): finds the newest point even when the
        // device clock was wrong and stamped readings far in the past or future.
        '&startTs=1&endTs=' + (now + 365 * 24 * 3600 * 1000) +
        '&limit=1&agg=NONE&orderBy=DESC';
    self.ctx.http.get(url).subscribe(function (res) {
        W.pollBusy = false;
        if (!deviceRef() || deviceRef().id !== reqId) return;   // device changed meanwhile
        W.rest = W.rest || {};
        Object.keys(res || {}).forEach(function (k) {
            var pt = res[k] && res[k][0];
            if (pt && pt.ts && pt.value !== '' && pt.value !== null) {
                var prev = W.rest[k];
                W.rest[k] = { ts: pt.ts, val: pt.value };
                if (k === 'v1' && prev && prev.ts !== pt.ts) W.lastRx = Date.now();
            }
        });
        self.onDataUpdated();
    }, function () { W.pollBusy = false; });
}

function latestNum(name) {
    var l = latest(name);
    if (!l || l.val === null || l.val === '') return null;
    var n = parseFloat(l.val);
    return isNaN(n) ? null : n;
}

// ---- build ----
function buildTiles() {
    var html = '';
    var rows = [['in', 'IN V'], ['ina', 'IN A'], null, ['out', 'OUT V'], ['outa', 'OUT A'], 'badge', null, ['w', 'W'], ['kwh', 'kWh']];
    for (var t = 0; t < 3; t++) {
        html += '<div class="aipc-tile ' + LCLS[t] + '" data-t="' + t + '"><div class="aipc-tbar">' + LINE[t] + '</div><div class="aipc-rows">';
        rows.forEach(function (r) {
            if (r === null) html += '<div class="aipc-div"></div>';
            else if (r === 'badge') html += '<div class="aipc-badge"></div>';
            else html += '<div class="aipc-row"><span class="lbl">' + r[1] + '</span><span class="val" data-r="' + r[0] + '">--</span></div>';
        });
        html += '</div></div>';
    }
    W.$c.find('.aipc-tiles').html(html);
}

self.onInit = function () {
    W.$c = self.ctx.$container;
    W.$root = W.$c.find('.aipc');
    W.flag = null;
    W.lastEvTs = null;
    W.lastLogTs = null;
    W.sysAlarmText = '';
    W.selId = loadSel();
    buildTiles();

    W.$c.find('.aipc-devsel').on('change', function () { W.picked = true; selectDevice(this.value); });

    W.$c.find('.aipc-tab').on('click', function () {
        var tab = this.getAttribute('data-tab');
        W.$c.find('.aipc-tab').removeClass('on');
        this.classList.add('on');
        W.$c.find('.aipc-panel').hide();
        W.$c.find('.aipc-panel[data-panel="' + tab + '"]').show();
        if (tab === 'ota') loadOta();
    });
    W.$c.find('.aipc-refresh').on('click', function () { loadEvents(); loadLogs(); loadOta(); });
    W.$c.find('.aipc-ota-btn').on('click', function () { startOta(this.getAttribute('data-ota')); });

    W.timer = setInterval(tick, 1000);
    W.pollTimer = setInterval(pollLatest, POLL_MS);
    tick();
    self.onResize();
    self.onDataUpdated();
    pollLatest();
    loadEvents();
    loadLogs();
    loadOta();
};

self.onResize = function () {
    if (!W.$root) return;
    var w = self.ctx.width || W.$root.width();
    W.$root.toggleClass('narrow', w < 640).toggleClass('xs', w < 420);
};

self.onDestroy = function () {
    if (W.timer) clearInterval(W.timer);
    if (W.pollTimer) clearInterval(W.pollTimer);
    clearTimeout(W.otaTimer);
};

// Clock + header system alarm (two alarms are shown in turn, like the display).
function tick() {
    W.$c.find('.aipc-clock').text(fmtParts(new Date(), false).split('  ')[1]);

    // Going online <-> offline needs a repaint even when no data arrives.
    var on = isLive();
    if (on !== W.shownOnline) self.onDataUpdated();
    // Update buttons depend on LIVE: re-check them as soon as it changes (the update
    // status often loads before the first live reading, which left them greyed out).
    if (on !== W.otaShownOnline) { W.otaShownOnline = on; if (W.ota) renderOta(); }

    var f = on ? W.flag : null, msgs = [];   // offline: no alarms shown
    if (f !== null) {
        if (bit(f, 22)) msgs.push('CHANGEOVER NOT POSSIBLE');
        if (bit(f, 23)) msgs.push('INVERTER CANNOT TAKE LOAD');
    }
    var $t = W.$c.find('.aipc-title');
    if (msgs.length) {
        $t.addClass('alarm').text(msgs[Math.floor(Date.now() / 2400) % msgs.length]);
    } else {
        $t.removeClass('alarm').text('AIPC Monitor');
    }
    renderLive();
}

// Keys the widget needs in its datasource.
var NEED_KEYS = ['v1', 'v2', 'v3', 'v4', 'i1', 'i2', 'i3', 'i4', 'p1', 'p2', 'p3', 'p4',
                 'c1', 'c2', 'c3', 'c4', 'batt', 'evFlag', 'log'];

// Keys missing from the widget's datasource configuration.
function missingKeys() {
    var have = {};
    (self.ctx.datasources || []).forEach(function (ds) {
        (ds.dataKeys || []).forEach(function (k) { have[k.name] = true; });
    });
    (self.ctx.data || []).forEach(function (d) { if (d.dataKey) have[d.dataKey.name] = true; });
    return NEED_KEYS.filter(function (k) { return !have[k]; });
}

// LIVE = a new reading reached the browser within LIVE_MS, or the reading's own
// timestamp is recent. Using the arrival time means a wrong device / PC clock can't
// hide live data.
function isLive() {
    var l = latest('v1');
    if (!l) return false;
    if (W.lastRx && Date.now() - W.lastRx < LIVE_MS) return true;
    return Math.abs(Date.now() - l.ts) < LIVE_MS;
}

function renderLive() {
    var l = latest('v1');
    var live = isLive();
    W.$c.find('.aipc-live').text(live ? 'LIVE' : (l ? 'OFFLINE' : 'NO DATA')).toggleClass('off', !live);

    var msg;
    var miss = missingKeys();
    if (!deviceRef()) msg = 'No device: set the datasource to a device entity alias';
    else if (miss.length && !l) msg = 'Add these keys to the datasource: ' + miss.join(', ');
    else if (!l) msg = 'No readings received from the device yet (is it online and cloud-connected?)';
    else if (live) msg = 'Updated ' + fmtParts(new Date(l.ts), false);
    else msg = 'No data for over 1 minute. Last reading ' + fmtParts(new Date(l.ts), false);
    W.$c.find('.aipc-upd').text(msg);
    W.$root.toggleClass('stale', !!l && !live);
    return live;
}

// ---- readings ----
self.onDataUpdated = function () {
    try {
        updateReadings();
    } catch (e) {
        if (window.console) console.error('AIPC widget:', e);
    }
};

function updateReadings() {
    if (!W.$c) return;
    renderDeviceSelect();
    var dev = deviceRef();
    W.$c.find('.aipc-dev').text(dev ? dev.name : '');

    // Selected device changed (dashboard state / alias change): drop the old values.
    if (dev && W.shownDevId && dev.id !== W.shownDevId) {
        W.shownDevId = dev.id;
        selectDevice(dev.id);
        return;
    }
    if (dev) W.shownDevId = dev.id;

    // RTC coin battery: last known voltage (kept when offline), red + LOW below 1.5 V.
    var bv = latestNum('batt');
    var bLow = bv !== null && bv < BATT_LOW_V;
    W.$c.find('.aipc-batt')
        .text(bv === null ? 'Bat --' : 'Bat ' + bv.toFixed(2) + ' V' + (bLow ? ' LOW' : ''))
        .attr('title', bLow ? 'RTC coin battery is low - replace it' : 'RTC coin battery')
        .toggleClass('low', bLow);

    var ev = latest('evFlag');
    W.flag = ev ? Number(ev.val) : null;

    // Arrival time of a new reading (the first value seen is the stored one, not new).
    var lv = latest('v1');
    if (lv) {
        if (W.lastV1Ts !== undefined && lv.ts !== W.lastV1Ts) W.lastRx = Date.now();
        W.lastV1Ts = lv.ts;
    }

    var v = [], i = [], p = [], c = [];
    for (var n = 1; n <= 4; n++) {
        v.push(latestNum('v' + n)); i.push(latestNum('i' + n));
        p.push(latestNum('p' + n)); c.push(latestNum('c' + n));
    }
    // Online: show the readings. Offline (no new data for LIVE_MS): V / A / W go to 0,
    // relays / changeover / alarms go to the OFF state. kWh keeps the last total
    // (an energy counter does not reset). Never any data: "--".
    var online = renderLive();
    W.shownOnline = online;
    var hasData = latest('v1') !== null;
    if (!online) {
        for (var z = 0; z < 4; z++) { v[z] = 0; i[z] = 0; p[z] = 0; }
    }
    var live = hasData;
    var f = online ? W.flag : null;

    for (var t = 0; t < 3; t++) {
        var $tile = W.$c.find('.aipc-tile[data-t="' + t + '"]');
        var set = function (r, txt, cls) {
            var $v = $tile.find('[data-r="' + r + '"]');
            $v.text(txt).removeClass('c-r c-y c-b c-inv c-dim c-alert');
            if (cls) $v.addClass(cls);
        };
        set('kwh', num(c[t], 2));   // cumulative: shown even when offline

        if (!live) {
            ['in', 'ina', 'out', 'outa', 'w'].forEach(function (r) { set(r, '--', 'c-dim'); });
            $tile.find('.aipc-badge').text('');
        } else {
            set('in', num(v[t], 1));
            set('ina', num(i[t], 2));
            set('w', num(p[t], 0));

            // Who feeds this output. Without any event yet, assume its own line.
            // Offline: nothing is known to feed it -> 0, no badge.
            var src = t;
            if (!online) {
                set('out', '0', 'c-dim');
                set('outa', '0', 'c-dim');
                $tile.find('.aipc-badge').text('').removeClass('c-r c-y c-b c-inv c-dim c-alert');
                src = null;
            } else if (f !== null && !bit(f, t)) {
                src = -1;
                AUX_FEED[t].forEach(function (a) { if (src < 0 && bit(f, a.bit)) src = a.src; });
                if (src < 0 && bit(f, BIT_UPS_MAIN)) src = 3;
            }
            var $b = $tile.find('.aipc-badge').removeClass('c-r c-y c-b c-inv c-dim c-alert');
            if (src === null) {
                // offline: already set above
            } else if (src >= 0) {
                set('out', num(v[src], 1), 'c-' + LCLS[src]);
                set('outa', num(i[src], 2), 'c-' + LCLS[src]);
                $b.text(src !== t ? 'from ' + LINE[src] : '').addClass('c-' + LCLS[src]);
            } else {
                set('out', '0', 'c-dim');
                set('outa', '0', 'c-dim');
                $b.text('NO SUPPLY').addClass('c-alert');
            }
        }

        // Overload alarm on the tile title bar
        var bits = f !== null ? field(f, 11 + 3 * t, 3) : 0;
        var name = LINE[t], a = AUX_TO[t][0], b = AUX_TO[t][1], txt = name;
        if (bits) {
            switch (bits) {
                case 1: txt = name + ' OVERLOAD'; break;
                case 2: txt = name + '>' + a + ' OVERLOAD'; break;
                case 4: txt = name + '>' + b + ' OVERLOAD'; break;
                case 6: txt = name + '>' + a + ',' + b + ' OVERLOAD'; break;
                case 3: txt = name + '+' + name + '>' + a + ' OVERLOAD'; break;
                case 5: txt = name + '+' + name + '>' + b + ' OVERLOAD'; break;
                default: txt = name + ' ALL OVERLOAD';
            }
        }
        $tile.toggleClass('alarm', !!bits).find('.aipc-tbar').text(txt);
    }

    // Inverter strip
    var $inv = W.$c.find('.aipc-inv');
    $inv.find('[data-f="v"]').text(live ? num(v[3], 1) : '--');
    $inv.find('[data-f="i"]').text(live ? num(i[3], 2) : '--');
    $inv.find('[data-f="p"]').text(live ? num(p[3], 0) : '--');
    $inv.find('[data-f="c"]').text(num(c[3], 2));
    var feeding = online && f !== null && bit(f, BIT_UPS_MAIN);
    var invState = !hasData ? '' : !online ? 'OFFLINE' : (f === null ? '' : (feeding ? 'FEEDING' : 'STANDBY'));
    $inv.find('.aipc-inv-state').text(invState).toggleClass('feeding', feeding);
    var ib = f !== null ? field(f, 20, 2) : 0;
    var invTxt = ib === 1 ? 'INV<br>OVER<br>LOAD' : ib === 2 ? 'INV<br>OVER<br>POWER' : ib === 3 ? 'INV<br>OVER LOAD<br>+POWER' : 'INV';
    $inv.toggleClass('alarm', !!ib).find('.aipc-inv-name').html(invTxt);

    // New event / log line arrived -> refresh that list
    if (ev && ev.ts !== W.lastEvTs) { W.lastEvTs = ev.ts; loadEvents(); }
    var lg = latest('log');
    // A new log line can be a WiFi module restart, which also goes in the Events list.
    if (lg && lg.ts !== W.lastLogTs) { W.lastLogTs = lg.ts; loadLogs(); loadEvents(); }
}

// ---- history over the ThingsBoard REST API ----
// ThingsBoard's "no entity" id: the widget editor preview, or a Function datasource.
var NULL_UUID = '13814000-1dd2-11b2-8080-808080808080';
var NO_DEVICE = 'NO_DEVICE';

// ---- devices ----
// An alias can resolve to several devices: ThingsBoard then gives one datasource per
// device. The widget shows one device at a time, chosen in this order:
//   1. the device passed by the dashboard state (opened from a device list);
//   2. the device picked in the widget's dropdown (remembered per widget);
//   3. the first device that has data, else the first device.
function devices() {
    var list = [], seen = {};
    (self.ctx.datasources || []).forEach(function (ds) {
        var id = ds.entityId || (ds.entity && ds.entity.id && ds.entity.id.id);
        if (!id || id === NULL_UUID || seen[id]) return;
        seen[id] = true;
        list.push({
            id: id,
            type: ds.entityType || (ds.entity && ds.entity.id && ds.entity.id.entityType) || 'DEVICE',
            name: ds.entityLabel || ds.entityName || id
        });
    });
    return list;
}
function stateEntityId() {
    try {
        var p = self.ctx.stateController && self.ctx.stateController.getStateParams();
        return (p && p.entityId && p.entityId.id) || null;
    } catch (e) { return null; }
}
function hasV1(id) {
    return (self.ctx.data || []).some(function (d) {
        var last = d.data && d.data[d.data.length - 1];
        return d.datasource && d.datasource.entityId === id && d.dataKey && d.dataKey.name === 'v1' &&
            last && last[0] && last[1] !== '' && last[1] !== null;
    });
}
function deviceRef() {
    var list = devices();
    if (!list.length) return null;
    // A pick made in the dropdown during this visit wins over the dashboard state.
    var want = W.picked ? [W.selId, stateEntityId()] : [stateEntityId(), W.selId];
    for (var w = 0; w < want.length; w++) {
        for (var k = 0; k < list.length; k++) if (want[w] && list[k].id === want[w]) return list[k];
    }
    for (var j = 0; j < list.length; j++) if (hasV1(list[j].id)) return list[j];
    return list[0];
}

var SEL_KEY = function () { return 'aipcSel_' + ((self.ctx.widget && self.ctx.widget.id) || 'w'); };
function loadSel() { try { return localStorage.getItem(SEL_KEY()); } catch (e) { return null; } }
function saveSel(id) { try { localStorage.setItem(SEL_KEY(), id); } catch (e) { } }

// Fill the device dropdown (only shown when there is more than one device).
function renderDeviceSelect() {
    var list = devices(), $s = W.$c.find('.aipc-devsel');
    var sig = list.map(function (d) { return d.id + ':' + d.name; }).join('|');
    if (sig !== W.devSig) {
        W.devSig = sig;
        $s.html(list.map(function (d) {
            return '<option value="' + esc(d.id) + '">' + esc(d.name) + '</option>';
        }).join(''));
    }
    $s.toggle(list.length > 1);
    var cur = deviceRef();
    if (cur && $s.val() !== cur.id) $s.val(cur.id);
}

// Switch to another device: forget the previous device's values and reload.
function selectDevice(id) {
    W.selId = id;
    saveSel(id);
    W.rest = {};
    W.lastV1Ts = undefined;
    W.lastRx = 0;
    W.lastEvTs = null;
    W.lastLogTs = null;
    W.pollBusy = W.evBusy = W.logBusy = W.otaLoading = false;
    W.ota = {};
    otaMsg('esp', ''); otaMsg('stm', '');
    loadOta();
    W.$c.find('[data-panel="ev"]').html('<div class="aipc-empty">Loading events…</div>');
    W.$c.find('[data-panel="log"]').html('<div class="aipc-empty">Loading log…</div>');
    self.onDataUpdated();
    pollLatest();
    loadEvents();
    loadLogs();
}

// cb(result) with result = object, null (request failed) or NO_DEVICE.
// Results for a device that is no longer selected are dropped.
function getTimeseries(keys, limit, cb) {
    var dev = deviceRef();
    if (!dev) { cb(NO_DEVICE); return; }
    var reqId = dev.id, done = cb;
    cb = function (res) {
        var cur = deviceRef();
        if (res !== NO_DEVICE && (!cur || cur.id !== reqId)) { W.evBusy = W.logBusy = false; return; }
        done(res);
    };
    var now = Date.now();
    var url = '/api/plugins/telemetry/' + dev.type + '/' + dev.id +
        '/values/timeseries?keys=' + keys + '&startTs=' + (now - HISTORY_MS) + '&endTs=' + now +
        '&limit=' + limit + '&agg=NONE&orderBy=DESC';
    self.ctx.http.get(url).subscribe(function (res) { cb(res || {}); }, function () { cb(null); });
}
var NO_DEVICE_MSG = '<div class="aipc-empty">No device selected. Use a device entity alias as the ' +
    'datasource (the widget editor preview has no device, so logs can\'t load there).</div>';

function loadEvents() {
    if (W.evBusy) return;
    W.evBusy = true;
    getTimeseries('evFlag,evPrev,evTime,log', EV_LIMIT, function (res) {
        W.evBusy = false;
        var $p = W.$c.find('[data-panel="ev"]');
        if (res === NO_DEVICE) { $p.html(NO_DEVICE_MSG); return; }
        if (!res) { $p.html('<div class="aipc-empty">Couldn\'t load events.</div>'); return; }

        // Merge the three keys by timestamp (they arrive in one message).
        var byTs = {};
        function put(key, prop) {
            (res[key] || []).forEach(function (pt) {
                var r = byTs[pt.ts] || (byTs[pt.ts] = { ts: pt.ts, flag: null, prev: null, time: 0 });
                r[prop] = Number(pt.value);
            });
        }
        put('evFlag', 'flag'); put('evPrev', 'prev'); put('evTime', 'time');
        var recs = Object.keys(byTs).map(function (k) { return byTs[k]; })
            .filter(function (r) { return r.flag !== null; })
            .sort(function (a, b) { return a.ts - b.ts; });

        // Decode oldest -> newest exactly like the WiFi module does, then show newest first.
        // Each row keeps its time (ts) and order (seq) so the lists can be merged.
        var rows = [], seq = 0, OL_MASK_ON = function (f) { return field(f, OL_LO, OL_N) !== 0; };
        function add(ts, when, msg, cls) { rows.push({ ts: ts, seq: seq++, when: when, msg: msg, cls: cls }); }
        recs.forEach(function (r, idx) {
            var prev = r.prev !== null ? r.prev : (idx ? recs[idx - 1].flag : 0);
            var f = r.flag, when = fmtEvTime(r);
            for (var b = 0; b <= 23; b++) {
                if (bit(f, b) === bit(prev, b)) continue;
                var on = bit(f, b), msg = EV_TXT[b], cls = '';
                if (b <= 10) { msg += ' — <span class="' + (on ? 'on">ON' : 'off">OFF') + '</span>'; }
                else if (b <= 21) { if (!on) continue; cls = 'alm'; }
                else { msg += on ? ' — <span class="alm">alert</span>' : ' — <span class="ok">cleared</span>'; }
                add(r.ts, when, msg, cls);
            }
            if (OL_MASK_ON(prev) && !OL_MASK_ON(f) && !bit(f, BIT_RESTART)) {
                add(r.ts, when, TXT_OL_CLEARED, 'ok');
            }
            if (bit(f, BIT_RESTART)) add(r.ts, when, TXT_STM_RESTART, '');
        });

        // WiFi module restarts: the device logs "[BOOT] device restarted (<reason>)".
        // Shown like the web Log page: "WiFi module restarted" with the reason below.
        (res.log || []).forEach(function (pt) {
            var m = /^\[BOOT\] device restarted \((.*)\)/.exec(String(pt.value || ''));
            if (!m) return;
            add(pt.ts, fmtParts(new Date(pt.ts), false),
                'WiFi module restarted<br><span class="off">' + esc(m[1]) + '</span>', '');
        });

        rows.sort(function (a, b) { return (b.ts - a.ts) || (b.seq - a.seq); });

        if (!rows.length) { $p.html('<div class="aipc-empty">No events in the last 30 days.</div>'); return; }
        var html = '<table class="aipc-tbl">';
        rows.forEach(function (r) {
            html += '<tr><td class="t">' + r.when + '</td><td class="' + r.cls + '">' + r.msg + '</td></tr>';
        });
        $p.html(html + '</table>');
    });
}

function loadLogs() {
    if (W.logBusy) return;
    W.logBusy = true;
    getTimeseries('log', LOG_LIMIT, function (res) {
        W.logBusy = false;
        var $p = W.$c.find('[data-panel="log"]');
        if (res === NO_DEVICE) { $p.html(NO_DEVICE_MSG); return; }
        if (!res) { $p.html('<div class="aipc-empty">Couldn\'t load the device log.</div>'); return; }
        var pts = (res.log || []).slice().sort(function (a, b) { return b.ts - a.ts; });
        if (!pts.length) { $p.html('<div class="aipc-empty">No log lines in the last 30 days.</div>'); return; }
        var html = '<table class="aipc-tbl">';
        pts.forEach(function (pt) {
            html += '<tr><td class="t">' + fmtParts(new Date(pt.ts), false) + '</td><td>' + esc(pt.value) + '</td></tr>';
        });
        $p.html(html + '</table>');
    });
}

// ---- Software update (OTA) ----
// Two separate updates, each with its own button and its own device command (RPC):
//   WiFi module (ESP): ThingsBoard FIRMWARE package titled AIPC_ESP -> RPC "startOTA"
//   Main module (STM): ThingsBoard SOFTWARE package titled AIPC_STM -> RPC "startStmOTA"
// The device reports both in client attributes (fw_* = ESP, sw_* = STM).
var OTA_KEYS = 'current_fw_version,fw_update_available,target_fw_version,fw_state,fw_progress,fw_error,' +
    'current_sw_version,sw_update_available,target_sw_version,sw_state,sw_progress,sw_error,' +
    'fw_title,fw_version,sw_title,sw_version';
var OTA = {
    esp: { p: 'fw', rpc: 'startOTA', name: 'WiFi module', title: 'AIPC_ESP', type: 'Firmware',
           busy: ['DOWNLOADING', 'UPDATING'] },
    stm: { p: 'sw', rpc: 'startStmOTA', name: 'main module', title: 'AIPC_STM', type: 'Software',
           busy: ['DOWNLOADING', 'FLASHING', 'APPLYING'] }
};
var OTA_POLL_MS = 4000;

// Compare "1.2.3"-style versions (first a.b.c in the text): -1 / 0 / 1, null if either
// has none or a 2nd/3rd number > 99 (the main module packs its version as
// major*10000 + minor*100 + patch, so those can't be used).
function verNum(v) {
    var m = /(\d+)\.(\d+)\.(\d+)/.exec(String(v || ''));
    if (!m || +m[2] > 99 || +m[3] > 99) return null;
    return (+m[1]) * 10000 + (+m[2]) * 100 + (+m[3]);
}
function verCmp(a, b) {
    var x = verNum(a), y = verNum(b);
    if (x === null || y === null) return null;
    return x < y ? -1 : x > y ? 1 : 0;
}

function otaVal(k) { var a = W.ota && W.ota[k]; return a === undefined || a === null ? '' : a; }
function otaBusy(which) { return OTA[which].busy.indexOf(String(otaVal(OTA[which].p + '_state'))) >= 0; }

function loadOta() {
    var dev = deviceRef();
    if (!dev || W.otaLoading) return;
    W.otaLoading = true;
    var reqId = dev.id;
    var url = '/api/plugins/telemetry/' + dev.type + '/' + dev.id + '/values/attributes?keys=' + OTA_KEYS;
    self.ctx.http.get(url).subscribe(function (res) {
        W.otaLoading = false;
        if (!deviceRef() || deviceRef().id !== reqId) return;
        var m = {};
        (res || []).forEach(function (a) { m[a.key] = a.value; });
        W.ota = m;
        renderOta();
    }, function () { W.otaLoading = false; });
}

function otaStatusText(which) {
    var p = OTA[which].p, st = String(otaVal(p + '_state') || 'IDLE'), pr = Number(otaVal(p + '_progress')) || 0;
    switch (st) {
        case 'DOWNLOADING': return ['Downloading ' + pr + '%', 'new'];
        case 'UPDATING':    return ['Installing ' + pr + '%', 'new'];
        case 'FLASHING':    return ['Sending to main module…', 'new'];
        case 'APPLYING':    return ['Main module installing & restarting…', 'new'];
        case 'UPDATED':     return ['Updated', 'ok'];
        case 'FAILED':      return ['Failed: ' + (otaVal(p + '_error') || 'unknown error'), 'bad'];
    }
    return ['Ready', ''];
}

function renderOta() {
    if (!W.$c) return;
    var online = isLive(), anyBusy = otaBusy('esp') || otaBusy('stm');
    ['esp', 'stm'].forEach(function (which) {
        var o = OTA[which], p = o.p, $card = W.$c.find('.aipc-ota-card[data-ota="' + which + '"]');
        var cur = otaVal('current_' + p + '_version');
        var avail = otaVal(p + '_update_available') === true || otaVal(p + '_update_available') === 'true';
        var target = otaVal('target_' + p + '_version');
        var assignedTitle = otaVal(p + '_title'), assignedVer = otaVal(p + '_version');

        // The device publishes fw_state / sw_state with its update status; without them it is
        // still running firmware from before the cloud-update feature (or never connected).
        var reported = otaVal(p + '_state') !== '';
        var titleOk = !assignedTitle || String(assignedTitle).toLowerCase() === o.title.toLowerCase();

        // Main module: the version it reports in its event frames (older STM firmware:
        // the last version installed from the cloud).
        $card.find('[data-o="cur"]').text(cur ? 'v' + cur : (which === 'stm' ? 'not reported yet' : '--'));

        var newTxt, newCls = '';
        if (avail && target) { newTxt = 'v' + target + ' available'; newCls = 'new'; }
        else if (!assignedVer) newTxt = 'No update assigned';
        else if (!titleOk) { newTxt = 'v' + assignedVer + ' - wrong title'; newCls = 'bad'; }
        else if (cur && (String(assignedVer) === String(cur) || verCmp(assignedVer, cur) === 0)) {
            newTxt = 'Up to date (v' + cur + ', same version)'; newCls = 'ok';
        }
        else if (cur && verCmp(assignedVer, cur) < 0) { newTxt = 'v' + assignedVer + ' assigned (older)'; newCls = 'bad'; }
        else { newTxt = 'v' + assignedVer + ' assigned'; }
        $card.find('[data-o="new"]').text(newTxt).attr('class', newCls);

        var st = otaStatusText(which);
        $card.find('[data-o="st"]').text(st[0]).attr('class', st[1]);

        var busy = otaBusy(which), pr = Number(otaVal(p + '_progress')) || 0;
        $card.find('.aipc-ota-bar').toggleClass('on', busy).find('i').css('width', (busy ? pr : 0) + '%');

        // Why the button can't be used, shown under it (empty when it can).
        var why = '';
        if (busy) why = '';
        else if (!online) why = 'Device is offline - it must be LIVE to update.';
        else if (anyBusy) why = 'Another update is running - wait for it to finish.';
        else if (!reported) why = 'The device has not reported its update status. Flash it once with the new ' +
            'firmware (cable / local page), then check it is connected to the cloud.';
        else if (!assignedVer) why = 'No package assigned. In ThingsBoard: OTA updates -> add a ' + o.type +
            ' package titled ' + o.title + ', then assign it to this device or its profile.';
        else if (!titleOk) why = 'The assigned package is titled "' + assignedTitle + '". It must be ' + o.type +
            ' type with the title ' + o.title + '.';
        else if (!avail && cur && verCmp(assignedVer, cur) === 0) why = 'The ' + o.name + ' is already running v' +
            cur + ' - same version as the assigned package, nothing to update.';
        else if (!avail && cur && verCmp(assignedVer, cur) < 0) why = 'Assigned v' + assignedVer +
            ' is older than the running v' + cur + '. Give the package a higher version.';
        else if (!avail && which === 'esp') why = 'Assigned v' + assignedVer + ' is not newer than the running v' +
            (cur || '?') + '. Give the package a higher version.';
        else if (!avail && verCmp(assignedVer, assignedVer) === null) why = 'Version "' + assignedVer +
            '" must look like 1.2.3 (the 2nd and 3rd numbers 0-99).';
        else if (!avail) why = 'v' + assignedVer + ' is already installed on the main module.';
        $card.find('.aipc-ota-why').text(why);
        // Must be a real boolean: .prop('disabled', undefined) READS the property instead of
        // setting it, which left the button disabled for good.
        $card.find('.aipc-ota-btn').prop('disabled', !!(!online || anyBusy || !avail || W.otaSending));
    });

    // Keep polling while an update runs (fast) or while the tab is open (slower).
    var visible = W.$c.find('.aipc-panel[data-panel="ota"]').is(':visible');
    clearTimeout(W.otaTimer);
    if (anyBusy || visible) W.otaTimer = setTimeout(loadOta, anyBusy ? OTA_POLL_MS : 15000);
}

function otaMsg(which, text, cls) {
    W.$c.find('.aipc-ota-card[data-ota="' + which + '"] .aipc-ota-msg').text(text || '').attr('class', 'aipc-ota-msg ' + (cls || ''));
}

function startOta(which) {
    var o = OTA[which], dev = deviceRef();
    if (!dev) return;
    var target = otaVal('target_' + o.p + '_version');
    var warn = which === 'esp'
        ? 'The WiFi module will download v' + target + ', install it and restart (about 1 minute, the device is offline meanwhile).'
        : 'The main module will be updated to v' + target + ' and restart. Outputs may switch briefly. Do not power off during the update (1-2 minutes).';
    if (!window.confirm('Update the ' + o.name + '?\n\n' + warn)) return;

    W.otaSending = true;
    renderOta();
    otaMsg(which, 'Sending command to the device…', '');
    self.ctx.http.post('/api/rpc/twoway/' + dev.id, { method: o.rpc, params: {}, timeout: 15000 }).subscribe(function (res) {
        W.otaSending = false;
        var ok = res && (res.success === true || res.success === 'true');
        otaMsg(which, (res && res.message) || (ok ? 'Update started' : 'Device refused the update'), ok ? 'ok' : 'bad');
        loadOta();
    }, function (err) {
        W.otaSending = false;
        var s = err && err.status;
        otaMsg(which, s === 408 || s === 504 ? 'Device did not answer (offline?)' :
                      s === 403 ? 'You are not allowed to update this device' :
                      'Could not send the command (' + (s || 'error') + ')', 'bad');
        renderOta();
    });
}

self.typeParameters = function () {
    // An alias may hold several devices; the widget shows one, chosen in its dropdown.
    return { maxDatasources: -1, dataKeysOptional: false, singleEntity: false };
};
