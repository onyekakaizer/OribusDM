/* OribusDM - PS4 download manager
 * web_paste_server.cpp - POSIX socket HTTP server + responsive "paste link" UI.
 */
#include "web_paste_server.hpp"

#include "boot_log.hpp"
#include "control_api.hpp"
#include "file_manager.hpp"
#include "hot_refresh.hpp"
#include "http_request_framer.hpp"
#include "http_util.hpp"
#include "idm_engine.hpp"
#include "install_api.hpp"
#include "job_locks.hpp"
#include "job_status_json.hpp"
#include "log_tail.hpp"
#include "oribus.hpp"
#include "package_installer.hpp"
#include "pkg_header.hpp"
#include "ps4_modules.hpp"
#include "storage_diag.hpp"
#include "storage_display.hpp"
#include "stream_bridge.hpp"
#include "thread_util.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <exception>
#include <vector>

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

#include <orbis/libkernel.h>

namespace oribus {

namespace {

// The stream-push relay carries one binary chunk; leave room for headers.
constexpr size_t kMaxServerRequestBytes = kStreamChunkBytes + 32 * 1024;

bool name_in_list(const std::vector<std::string> &names, const std::string &name)
{
    return std::find(names.begin(), names.end(), name) != names.end();
}

// Compare save directories without caring about a trailing slash.
std::string normalized_dir(std::string dir)
{
    while (dir.size() > 1 && dir.back() == '/')
        dir.pop_back();
    return dir;
}


constexpr int kListenBacklog = 16;

const char *kPageHtml = R"HTML(<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1, viewport-fit=cover">
<meta name="theme-color" content="#0b0f16">
<title>OribusDM &middot; Send to PS4</title>
<style>
  :root {
    --bg: #0b0f16;
    --panel: #141b26;
    --panel-2: #1b2534;
    --line: #263242;
    --text: #e8eef7;
    --muted: #8a9bb2;
    --accent: #4c8dff;
    --accent-2: #22c78a;
    --danger: #ff5f6d;
  }
  * { box-sizing: border-box; -webkit-tap-highlight-color: transparent; }
  body {
    margin: 0; padding: 22px 16px 48px;
    background: radial-gradient(1200px 600px at 50% -10%, #16243a 0%, var(--bg) 55%) fixed;
    color: var(--text);
    font: 16px/1.5 -apple-system, BlinkMacSystemFont, "Segoe UI", Roboto, Helvetica, Arial, sans-serif;
  }
  .wrap { max-width: 720px; margin: 0 auto; }
  header { display: flex; align-items: center; gap: 12px; margin-bottom: 18px; }
  .logo {
    width: 44px; height: 44px; border-radius: 12px; flex: 0 0 auto;
    background: linear-gradient(145deg, var(--accent), #7a5cff);
    display: grid; place-items: center; font-weight: 800; font-size: 18px; letter-spacing: .5px;
    color: #fff; box-shadow: 0 8px 24px rgba(76,141,255,.35);
  }
  h1 { font-size: 20px; margin: 0; letter-spacing: .2px; }
  .sub { color: var(--muted); font-size: 13px; margin-top: 2px; }
  /* Every top-level card/storage bar owns the same vertical gap, so the
     storage selector border can never touch the DIRECT INSTALL (PKG) card. */
  .card, .storage-bar {
    background: linear-gradient(180deg, var(--panel) 0%, var(--panel-2) 100%);
    border: 1px solid var(--line); border-radius: 16px; padding: 16px;
    box-shadow: 0 12px 32px rgba(0,0,0,.35);
    margin: 0 0 16px;
  }
  label { display: block; font-size: 13px; color: var(--muted); margin-bottom: 8px; text-transform: uppercase; letter-spacing: .08em; }
  textarea {
    width: 100%; min-height: 128px; resize: vertical; padding: 14px;
    border-radius: 12px; border: 1px solid var(--line);
    background: #0e141d; color: var(--text); font: 14px/1.5 ui-monospace, SFMono-Regular, Menlo, monospace;
    outline: none;
  }
  textarea:focus { border-color: var(--accent); box-shadow: 0 0 0 3px rgba(76,141,255,.18); }
  .row { display: flex; gap: 10px; margin-top: 12px; }
  button {
    appearance: none; border: 0; border-radius: 12px; padding: 14px 18px;
    font-size: 16px; font-weight: 700; color: #fff; cursor: pointer;
    background: linear-gradient(145deg, #4c8dff, #2f6fe0);
    box-shadow: 0 8px 20px rgba(76,141,255,.32); flex: 1;
    transition: transform .06s ease, filter .15s ease;
  }
  button:active { transform: translateY(1px); filter: brightness(.95); }
  button.ghost { background: #1e2938; color: var(--muted); box-shadow: none; flex: 0 0 auto; }
  .hint { color: var(--muted); font-size: 13px; margin-top: 10px; }
  details.advanced { margin-top: 14px; border-top: 1px solid var(--line); padding-top: 12px; }
  details.advanced summary {
    cursor: pointer; color: var(--muted); font-size: 13px; font-weight: 600;
    list-style: none; padding: 6px 0; user-select: none;
  }
  details.advanced summary::-webkit-details-marker { display: none; }
  details.advanced summary:before { content: "▸ "; color: var(--accent); }
  details.advanced[open] summary:before { content: "▾ "; }
  details.advanced label { margin-top: 12px; }
  details.advanced .opt { text-transform: none; letter-spacing: 0; color: var(--text-faint, #5d6c80); }
  input[type="url"], textarea.cookie {
    width: 100%; padding: 12px 14px; border-radius: 12px; border: 1px solid var(--line);
    background: #0e141d; color: var(--text); font: 14px/1.45 ui-monospace, SFMono-Regular, Menlo, monospace;
    outline: none; resize: vertical;
  }
  input[type="url"]:focus, textarea.cookie:focus {
    border-color: var(--accent); box-shadow: 0 0 0 3px rgba(76,141,255,.18);
  }
  .tip { color: var(--muted); font-size: 12px; line-height: 1.6; margin: 12px 0 0; }
  .tip b { color: var(--text); font-weight: 600; }
  .status { margin-top: 18px; }
  .status h2 { font-size: 14px; text-transform: uppercase; letter-spacing: .08em; color: var(--muted); margin: 0 0 10px; }
  .job {
    border: 1px solid var(--line); border-radius: 12px; padding: 12px 14px;
    margin-bottom: 10px; background: #101823;
  }
  .job .name { font-size: 14px; font-weight: 600; word-break: break-all; }
  .job .meta { display: flex; justify-content: space-between; gap: 10px; color: var(--muted); font-size: 12px; margin-top: 6px; }
  .bar { height: 8px; border-radius: 99px; background: #1d2836; overflow: hidden; margin-top: 10px; }
  .bar > i { display: block; height: 100%; width: 0; background: linear-gradient(90deg, var(--accent), var(--accent-2)); transition: width .35s ease; }
  .state-Completed { color: var(--accent-2); }
  .state-Failed, .state-Cancelled { color: var(--danger); }
  .state-Link-expired { color: #ffb020; }
  .devicecard { display: flex; flex-wrap: wrap; gap: 12px;
    align-items: center; justify-content: space-between; padding: 12px 16px; }
  .storage { color: var(--muted); font-size: 13px; line-height: 1.5; }
  .storage b { color: var(--text); font-weight: 600; }
  .saveto { display: flex; align-items: center; gap: 6px; flex-wrap: wrap; font-size: 13px; color: var(--muted); }
  .saveto button.seg { flex: 0 0 auto; padding: 7px 10px; font-size: 12px; border-radius: 9px;
    background: #1e2938; color: var(--muted); box-shadow: none; font-weight: 600; }
  .saveto button.seg.on { background: linear-gradient(145deg, #4c8dff, #2f6fe0); color: #fff; }
  .saveto button.seg:disabled { opacity: .45; cursor: not-allowed; }
  .file .badge.orphan { background: #2a2233; color: #c9a7ff; border-color: #4a3a66; }
  .file .badge.active { background: #3a2c12; color: #ffb020; border-color: #6b4d16; }
  button.mini.danger { background: #3a1a1f; color: #ffb3ba; }
  .job-actions { margin-top: 10px; display: flex; gap: 8px; flex-wrap: wrap; }
  button.mini {
    flex: 0 0 auto; padding: 8px 12px; font-size: 13px; border-radius: 10px;
    background: #24344a; color: #cfe0ff; box-shadow: none; font-weight: 600;
  }
  button.mini.primary { background: linear-gradient(145deg, #4c8dff, #2f6fe0); color: #fff; }
  button.mini.warn { background: #3a2c12; color: #ffb020; }
  button.mini:disabled { opacity: .5; cursor: not-allowed; }
  /* v1.0.25 job controls: Pause / Resume / Cancel on every card */
  .job-actions.ctl { margin-top: 10px; padding-top: 10px; border-top: 1px solid var(--line); }
  .refresh {
    margin-top: 10px; padding: 12px; border: 1px dashed var(--line);
    border-radius: 12px; background: #0d1420;
  }
  .refresh input {
    width: 100%; margin-bottom: 8px; padding: 10px 12px; border-radius: 10px;
    border: 1px solid var(--line); background: #0e141d; color: var(--text);
    font: 13px/1.4 ui-monospace, SFMono-Regular, Menlo, monospace; outline: none;
  }
  .refresh input:focus { border-color: var(--accent); box-shadow: 0 0 0 3px rgba(76,141,255,.18); }
  .refresh .row2 { display: flex; gap: 8px; }
  .refresh .row2 input { flex: 1 1 0; }
  .refresh .hintline { color: var(--muted); font-size: 12px; margin: 2px 0 10px; }
  .hotrefresh {
    margin-top: 10px; padding: 12px; border: 1px solid #6b4d16; border-radius: 12px;
    background: linear-gradient(180deg, rgba(255,176,32,.12), rgba(255,176,32,.05));
  }
  .hotrefresh .hotline { color: #ffb020; font-size: 13px; font-weight: 700; line-height: 1.45; }
  .hotrefresh .hotlabel {
    display: block; color: #d9b978; font-size: 11px; font-weight: 700;
    letter-spacing: .08em; text-transform: uppercase; margin: 10px 0 6px;
  }
  .hotrefresh input {
    width: 100%; padding: 10px 12px; border-radius: 10px;
    border: 1px solid #6b4d16; background: #1b160d; color: var(--text);
    font: 13px/1.4 ui-monospace, SFMono-Regular, Menlo, monospace; outline: none;
  }
  .hotrefresh input:focus { border-color: #ffb020; box-shadow: 0 0 0 3px rgba(255,176,32,.18); }
  .hotrefresh .row2 { display: flex; gap: 8px; margin-top: 8px; }
  .hotrefresh button.apply {
    flex: 0 0 auto; background: linear-gradient(145deg, #ffb020, #d98a00); color: #1b1408;
  }
  .freshlink {
    display: flex; align-items: center; gap: 10px; flex-wrap: wrap;
    margin-top: 10px; padding: 10px 12px; border-radius: 12px;
    border: 1px solid #2f6fe0; background: linear-gradient(180deg, rgba(76,141,255,.18), rgba(76,141,255,.07));
  }
  .freshlink .pill {
    color: #cfe0ff; font-size: 13px; font-weight: 800; letter-spacing: .01em;
  }
  .freshlink .why { color: #9fb8dd; font-size: 12px; flex: 1 1 auto; }
  .freshlink button.mini { flex: 0 0 auto; }
  .pathtag { text-transform: none; letter-spacing: 0; color: var(--muted); font-weight: 400; }
  .file {
    display: flex; align-items: center; gap: 10px;
    border: 1px solid var(--line); border-radius: 12px; padding: 10px 12px;
    margin-bottom: 8px; background: #101823;
  }
  .file .fname { flex: 1 1 auto; font-size: 14px; word-break: break-all; }
  .file .fmeta { flex: 0 0 auto; color: var(--muted); font-size: 12px; }
  .file .badge {
    flex: 0 0 auto; background: #3a2c12; color: #ffb020; border: 1px solid #6b4d16;
    border-radius: 8px; padding: 4px 8px; font-size: 11px; font-weight: 700; letter-spacing: .04em;
  }
  .file button.mini { padding: 7px 12px; }
  a.mini {
    flex: 0 0 auto; padding: 7px 12px; font-size: 13px; border-radius: 10px;
    background: #24344a; color: #cfe0ff; font-weight: 600; text-decoration: none;
    display: inline-block;
  }
  a.mini:hover { filter: brightness(1.12); }
  .dropzone {
    display: flex; align-items: center; gap: 14px; justify-content: space-between;
    padding: 16px; border: 1.5px dashed var(--line); border-radius: 14px;
    background: #0e141d; cursor: pointer; transition: border-color .15s ease, background .15s ease;
  }
  .dropzone.over { border-color: var(--accent); background: #101b2b; }
  .dropzone .drop-ico {
    width: 44px; height: 44px; flex: 0 0 auto; border-radius: 12px; display: grid;
    place-items: center; font-weight: 800; font-size: 12px; letter-spacing: .5px;
    color: #fff; background: linear-gradient(145deg, var(--accent), #7a5cff);
  }
  .dropzone .drop-copy { flex: 1 1 auto; min-width: 0; }
  .dropzone .drop-copy b { font-size: 14px; }
  .dropzone .drop-copy .sub2 { color: var(--muted); font-size: 12px; margin-top: 3px; }
  .pkgline { display: flex; justify-content: space-between; gap: 10px; color: var(--muted);
    font-size: 12px; margin-top: 8px; }
  .pkgline #pkg-state { color: var(--text); font-weight: 600; }
  .pkgline #pkg-speed { color: var(--accent-2); font-weight: 600; white-space: nowrap; }
  .toast {
    position: fixed; left: 50%; bottom: 26px; transform: translate(-50%, 20px);
    background: #16324f; border: 1px solid #27507a; color: #dbe9ff;
    padding: 12px 18px; border-radius: 12px; font-size: 14px;
    opacity: 0; pointer-events: none; transition: all .25s ease; max-width: 90vw;
  }
  .toast.show { opacity: 1; transform: translate(-50%, 0); }
  footer { text-align: center; color: #5d6c80; font-size: 12px; margin-top: 26px; }
</style>
</head>
<body>
<div class="wrap">
  <header>
    <div class="logo">OD</div>
    <div>
      <h1>OribusDM</h1>
      <div class="sub">Paste direct links &middot; they download on your PS4</div>
    </div>
  </header>

  <div class="card">
    <label for="urls">Download links (one per line)</label>
    <textarea id="urls" inputmode="url" autocapitalize="off" autocorrect="off" spellcheck="false"
      placeholder="https://example.com/game.pkg&#10;https://example.com/pack.zip"></textarea>
    <div class="row">
      <button id="send">Download on PS4</button>
      <button id="paste" class="ghost" type="button">Paste</button>
    </div>

    <details class="advanced" id="advanced">
      <summary>Blocked with 401 / 403? Add browser headers</summary>

      <label for="referer">Referer URL <span class="opt">(optional)</span></label>
      <input id="referer" type="url" inputmode="url" autocapitalize="off" autocorrect="off"
             spellcheck="false" placeholder="https://example.com/download-page.html">

      <label for="cookie">Cookie header <span class="opt">(optional)</span></label>
      <textarea id="cookie" class="cookie" rows="2" spellcheck="false" autocomplete="off"
                placeholder="session=abc123; cf_clearance=..."></textarea>

      <p class="tip">
        On the page that hosts the file, open <b>DevTools &rarr; Network</b>, reload,
        click the file request, then copy <b>Referer</b> from Request Headers and the
        whole <b>Cookie</b> value. Paste them here and the PS4 will send them with the
        probe and with every download connection. They are stored with the job so a
        paused download resumes with the same session.
      </p>
    </details>

    <div class="hint" id="hint">Direct http(s) links only. Saves to <span id="hint-target">__TARGET__</span></div>
  </div>

  <div class="card devicecard storage-bar">
    <div class="storage" id="storage">Storage: checking&hellip;</div>
    <div class="saveto">
      <span>Save to</span>
      <button class="seg" type="button" data-dir="/data/pkg">/data/pkg</button>
      <button class="seg" type="button" data-dir="/mnt/usb0" id="usb-btn">/mnt/usb0</button>
      <button class="seg" type="button" id="auto-install" title="Hand completed packages to the PS4 installer automatically">Auto-install PKGs: OFF</button>
    </div>
  </div>

  <div class="card">
    <label>Direct install (PKG)</label>
    <div id="pkg-drop" class="dropzone">
      <div class="drop-ico">PKG</div>
      <div class="drop-copy">
        <b>Drop a .pkg here</b>
        <div class="sub2">or choose a file &mdash; the console installs it without a second copy</div>
      </div>
      <button id="pkg-pick" class="mini" type="button">Choose .pkg</button>
      <input id="pkg-file" type="file" accept=".pkg" hidden>
    </div>
    <div class="bar" style="margin-top:12px"><i id="pkg-bar" style="width:0%"></i></div>
    <div class="pkgline">
      <span id="pkg-state">No package selected</span>
      <span id="pkg-pct"></span>
    </div>
    <div class="pkgline">
      <span id="pkg-note">The browser streams the package straight into the PS4 installer. Keep this tab open until it finishes.</span>
      <span id="pkg-speed"></span>
    </div>
  </div>

  <div class="status">
    <h2>Console queue</h2>
    <div id="jobs"><div class="job"><div class="name">Loading…</div></div></div>
  </div>

  <div class="status">
    <h2>Saved files <span id="files-path" class="pathtag"></span></h2>
    <div id="files"><div class="job"><div class="name">Loading…</div></div></div>
  </div>

  <footer>OribusDM __VERSION__ &middot; Title ID ORBD00001 &middot; writing to <span id="foot-target">__TARGET__</span></footer>
</div>
<div class="toast" id="toast"></div>

<script>
(function () {
  var textarea = document.getElementById('urls');
  var send = document.getElementById('send');
  var paste = document.getElementById('paste');
  var toast = document.getElementById('toast');
  var jobsHost = document.getElementById('jobs');
  var refererInput = document.getElementById('referer');
  var cookieInput = document.getElementById('cookie');
  var advanced = document.getElementById('advanced');

  // Refresh-link state, kept outside the DOM because the queue re-renders.
  // Declared before render()/listeners use them - a later `var` would hoist the
  // binding without a value and crash the whole script before any listener ran.
  var lastJobs = [];
  var refreshOpen = {};
  var refreshDraft = {};
  var expiredFocused = {};
  // Live hot-refresh banner state: the queue repaints every 2 s, so the draft
  // URL is kept outside the DOM and repaint pauses while its input is focused.
  var hotDraft = {};
  var hotOpen = {};
  var hotFocused = null;
  var storageEl = document.getElementById('storage');
  var usbBtn = document.getElementById('usb-btn');
  var autoInstallBtn = document.getElementById('auto-install');
  var autoInstallOn = false;
  var hintTarget = document.getElementById('hint-target');
  var footTarget = document.getElementById('foot-target');

  // Direct install (drag & drop PKG -> BGFT) state.
  var pkgDrop = document.getElementById('pkg-drop');
  var pkgPick = document.getElementById('pkg-pick');
  var pkgInput = document.getElementById('pkg-file');
  var pkgState = document.getElementById('pkg-state');
  var pkgPct = document.getElementById('pkg-pct');
  var pkgBar = document.getElementById('pkg-bar');
  var pkgNote = document.getElementById('pkg-note');
  var pkgSpeed = document.getElementById('pkg-speed');
  var pkgRelay = null;
  var pkgUnloadGuard = false;

  function anyRefreshOpen() {
    for (var key in refreshOpen) {
      if (refreshOpen[key]) return true;
    }
    return false;
  }

  // Any uncaught error is reported straight into the queue box instead of
  // leaving "Loading..." on screen forever.
  window.onerror = function (message, source, line, column) {
    var box = document.getElementById('jobs');
    if (box) {
      box.innerHTML = '<div class="job"><div class="name" style="color:#ff5f6d">' +
        'UI error: ' + esc(message) + '</div><div class="meta"><span>line ' +
        esc(line) + ':' + esc(column) + '</span></div></div>';
    }
    return false;
  };

  // Guarded: one unsupported API must never abort the script again.
  if (window.addEventListener) {
    window.addEventListener('unhandledrejection', function (event) {
      var box = document.getElementById('jobs');
      var reason = event && event.reason ? (event.reason.message || event.reason) : 'unknown';
      if (box) {
        box.innerHTML = '<div class="job"><div class="name" style="color:#ff5f6d">' +
          'Request failed: ' + esc(reason) + '</div></div>';
      }
    });
  }

  function flash(text, bad) {
    toast.textContent = text;
    toast.style.background = bad ? '#3a1a1f' : '#16324f';
    toast.style.borderColor = bad ? '#6b2b33' : '#27507a';
    toast.classList.add('show');
    clearTimeout(flash._t);
    flash._t = setTimeout(function () { toast.classList.remove('show'); }, 2600);
  }

  function fmtBytes(n) {
    if (!n) return '0 B';
    var units = ['B', 'KB', 'MB', 'GB', 'TB'], i = 0, v = n;
    while (v >= 1024 && i < units.length - 1) { v /= 1024; i++; }
    return (i === 0 ? v.toFixed(0) : v.toFixed(1)) + ' ' + units[i];
  }

  function fmtSpeed(n) {
    if (!n) return '';
    return fmtBytes(n) + '/s';
  }

  function esc(value) {
    return String(value === undefined || value === null ? '' : value)
      .replace(/&/g, '&amp;').replace(/</g, '&lt;').replace(/>/g, '&gt;')
      .replace(/"/g, '&quot;').replace(/'/g, '&#39;');
  }

  function render(jobs) {
    lastJobs = jobs;
    var host = document.getElementById('jobs');
    if (!jobs.length) {
      host.innerHTML = '<div class="job"><div class="name">Nothing queued yet.</div>' +
        '<div class="meta"><span>Paste a link above to begin</span></div></div>';
      return;
    }
    var html = '';
    var focusId = null;
    for (var i = 0; i < jobs.length; i++) {
      var j = jobs[i];
      var pct = j.total > 0 ? Math.min(100, (j.done / j.total) * 100) : 0;
      var meta = j.total > 0
        ? fmtBytes(j.done) + ' / ' + fmtBytes(j.total)
        : fmtBytes(j.done);
      var speed = j.speed > 0 ? fmtSpeed(j.speed) : '';
      var expired = (j.state === 'Link expired');
      var stateKey = String(j.state || '').replace(/\s+/g, '-');
      var refreshable = (j.state === 'Paused' || j.state === 'Failed' || expired);
      // A live Downloading job can report link_expired while healthy sockets
      // still drain. That is the one case where a fresh URL must be applied
      // without pausing the transfer.
      var hotExpired = (j.state === 'Downloading' && j.link_expired === true);
      // v1.0.33: the token is degrading but not expired yet. Offer the same
      // hot-refresh flow before the transfer stalls completely.
      var freshRecommended = (j.state === 'Downloading' && j.fresh_link_recommended === true);
      var showHot = hotExpired || freshRecommended;
      var activeStreams = Number(j.active_streams || 0);
      // v1.0.25 controls. `pause_requested` is returned by the control API the
      // moment a pause lands, before the workers have drained their sockets.
      var pausing = (j.pause_requested === true);
      var canPause = !pausing && (j.state === 'Downloading' || j.state === 'Queued' ||
                                  j.state === 'Probing');
      var canResume = (j.state === 'Paused' || j.state === 'Link expired' ||
                       j.state === 'Failed' || j.state === 'Cancelled');
      var canCancel = !(j.state === 'Completed' || j.state === 'Cancelled');
      if (hotExpired) hotOpen[j.id] = true;

      // A link that expired with saved bytes should put the refresh form in
      // front of the user immediately, exactly once, with the cursor in it.
      if (expired && !expiredFocused[j.id]) {
        refreshOpen[j.id] = true;
        expiredFocused[j.id] = true;
        focusId = j.id;
      } else if (!expired) {
        // Re-arm the auto-focus so a second expiry in the same session is just
        // as visible as the first.
        delete expiredFocused[j.id];
      }

      html += '<div class="job">' +
        '<div class="name">' + esc(j.name) + '</div>' +
        '<div class="bar"><i style="width:' + pct.toFixed(1) + '%"></i></div>' +
        '<div class="meta"><span class="state-' + esc(stateKey) + '">' + esc(j.state) +
        (speed ? ' · ' + speed : '') + '</span>' +
        '<span>' + esc(meta) + '</span></div>' +
        (expired
          ? '<div class="meta"><span style="color:#ffb020">Link expired (progress saved) &mdash; ' +
            'paste a new link in Refresh Link to continue</span></div>'
          : (hotExpired
               ? '<div class="meta"><span style="color:#ffb020">Streams still draining on the ' +
                 'expired token: ' + esc(activeStreams) + ' active</span></div>'
               : (j.error ? '<div class="meta"><span style="color:#ff5f6d">' + esc(j.error) + '</span></div>' : '')));

      if (pausing || canPause || canResume || canCancel) {
        html += '<div class="job-actions ctl">';
        if (pausing) {
          html += '<button class="mini warn" type="button" disabled>Pausing…</button>';
        } else if (canPause) {
          html += '<button class="mini" type="button" data-control="pause" data-job="' +
            j.id + '">Pause</button>';
        }
        if (canResume) {
          html += '<button class="mini primary" type="button" data-control="resume" data-job="' +
            j.id + '">Resume</button>';
        }
        if (canCancel) {
          html += '<button class="mini danger" type="button" data-control="cancel" data-job="' +
            j.id + '">Cancel</button>';
        }
        html += '</div>';
      }

      if (freshRecommended) {
        html += '<div class="freshlink" data-freshbanner="' + j.id + '">' +
          '<span class="pill">Fresh link will boost speed</span>' +
          (j.fresh_link_reason
            ? '<span class="why">' + esc(j.fresh_link_reason) + '</span>' : '') +
          '<button class="mini primary" type="button" data-fresh="' + j.id + '">' +
          'Refresh Link</button></div>';
      }

      if (showHot) {
        var hotValue = (hotDraft[j.id] || {}).url || '';
        html += '<div class="hotrefresh" data-hotform="' + j.id + '">' +
          '<div class="hotline">' +
          (hotExpired
            ? 'Link token expired (' + esc(activeStreams) + ' stream' +
              (activeStreams === 1 ? '' : 's') + ' still draining)'
            : 'Current link is degrading (' + esc(activeStreams) + ' stream' +
              (activeStreams === 1 ? '' : 's') + ' still draining)') +
          ' &mdash; paste a fresh link to restore full speed without stopping</div>' +
          '<label class="hotlabel" for="hot-' + j.id + '">Hot-Refresh Link</label>' +
          '<input id="hot-' + j.id + '" class="hot-url" data-hotdraft="' + j.id + '" ' +
          'autocapitalize="off" autocorrect="off" spellcheck="false" ' +
          'placeholder="Fresh signed URL (https://…)" value="' + esc(hotValue) + '">' +
          '<div class="row2"><button class="mini apply" type="button" data-hot-apply="' +
          j.id + '">Apply</button></div>' +
          '</div>';
      }

      if (refreshable) {
        var open = !!refreshOpen[j.id];
        var draft = refreshDraft[j.id] || {};
        html += '<div class="job-actions">' +
          '<button class="mini" type="button" data-refresh="' + j.id + '">' +
          (open ? 'Close' : 'Refresh link') + '</button></div>';

        if (open) {
          html += '<div class="refresh" data-form="' + j.id + '">' +
            '<input class="r-url" data-draft="' + j.id + '" autocapitalize="off" spellcheck="false" ' +
            'placeholder="Fresh download URL (https://…)" value="' + esc(draft.url || '') + '">' +
            '<div class="row2">' +
            '<input class="r-ref" data-draft="' + j.id + '" autocapitalize="off" spellcheck="false" ' +
            'placeholder="Referer (optional)" value="' + esc(draft.referer || '') + '">' +
            '<input class="r-cookie" data-draft="' + j.id + '" autocapitalize="off" spellcheck="false" ' +
            'placeholder="Cookie (optional)" value="' + esc(draft.cookie || '') + '">' +
            '</div>' +
            '<div class="hintline">Session links expire: open the download page again, copy the new ' +
            'link, and the PS4 resumes from the bytes it already has.</div>' +
            '<button class="mini primary" type="button" data-send="' + j.id + '">' +
            'Resume with new link</button>' +
            '</div>';
        }
      }

      html += '</div>';
    }
    host.innerHTML = html;

    if (focusId !== null) {
      var field = host.querySelector('.refresh[data-form="' + focusId + '"] .r-url');
      if (field) field.focus();
    }
  }

  function setAutoInstall(enabled) {
    autoInstallOn = enabled === true;
    if (!autoInstallBtn) return;
    autoInstallBtn.textContent = 'Auto-install PKGs: ' + (autoInstallOn ? 'ON' : 'OFF');
    autoInstallBtn.classList.toggle('on', autoInstallOn);
  }

  function updateStorage(data) {
    var storage = data.storage || {};
    var internal = storage.internal || {};
    var usb = storage.usb || {};
    var target = data.target || '';

    if (autoInstallBtn && data.settings) {
      setAutoInstall(data.settings.auto_install_pkgs === true);
    }

    if (hintTarget) hintTarget.textContent = target;
    if (footTarget) footTarget.textContent = target;

    if (storageEl) {
      // The server pre-formats a clean detail string: a refused probe yields
      // "(/data/pkg)", never "unavailable" or "0 B free".
      var internalDetail = internal.detail;
      if (!internalDetail) {
        internalDetail = (internal.ok && internal.total > 0)
          ? fmtBytes(internal.free) + ' free of ' + fmtBytes(internal.total)
          : '(/data/pkg)';
      }
      var text = '<b>Internal</b> ' + esc(internalDetail);
      if (data.usb_available) {
        var usbDetail = usb.detail;
        if (!usbDetail) {
          usbDetail = (usb.ok && usb.total > 0)
            ? fmtBytes(usb.free) + ' free'
            : '(' + (usb.mount || data.usb_path || '/mnt/usb0') + ')';
        }
        text += ' &middot; <b>USB</b> ' + esc(usbDetail);
      } else {
        text += ' &middot; <b>USB</b> not connected';
      }
      storageEl.innerHTML = text;
    }

    var norm = function (p) { return String(p || '').replace(/\/+$/, ''); };
    var usbPath = data.usb_path || '/mnt/usb0';
    var buttons = document.querySelectorAll('.saveto button[data-dir]');
    for (var i = 0; i < buttons.length; i++) {
      if (buttons[i].id === 'usb-btn') {
        // The stick may enumerate as usb0 or usb1; follow whatever the console
        // reports so the switch always targets the mounted one.
        buttons[i].setAttribute('data-dir', usbPath);
        buttons[i].textContent = usbPath.replace(/\/+$/, '');
        buttons[i].disabled = !data.usb_available;
      }
      var dir = buttons[i].getAttribute('data-dir');
      buttons[i].classList.toggle('on', norm(dir) === norm(target));
    }
  }

  var saveto = document.querySelector('.saveto');
  if (saveto) {
    saveto.addEventListener('click', function (event) {
      var button = event.target.closest('button[data-dir]');
      if (!button || button.disabled) return;
      var dir = button.getAttribute('data-dir');
      fetch('api/target', {
        method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({ dir: dir })
      }).then(function (r) { return r.json(); })
        .then(function (data) {
          if (!data.ok) { flash(data.error || 'Could not switch folder', true); return; }
          flash('New downloads go to ' + data.target);
          refreshFiles();
          refresh();
        })
        .catch(function () { flash('Could not reach the PS4', true); });
    });
  }

  if (autoInstallBtn) {
    autoInstallBtn.addEventListener('click', function () {
      var next = !autoInstallOn;
      autoInstallBtn.disabled = true;
      fetch('api/settings', {
        method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({ auto_install_pkgs: next })
      }).then(function (r) { return r.json(); })
        .then(function (data) {
          autoInstallBtn.disabled = false;
          if (!data.ok) { flash(data.error || 'Could not change auto-install', true); return; }
          setAutoInstall(data.auto_install_pkgs === true);
          flash(autoInstallOn ? 'Completed PKGs install automatically'
                              : 'Auto-install disabled');
        })
        .catch(function () {
          autoInstallBtn.disabled = false;
          flash('Could not reach the PS4', true);
        });
    });
  }

  // ---------------------------------------------------------------------
  // Direct install: the browser owns the File and feeds BGFT's Range reads.
  // ---------------------------------------------------------------------
  function pkgUi(stateText, percent, noteText, speedText, bad) {
    if (pkgState) {
      pkgState.textContent = stateText;
      pkgState.style.color = bad ? '#ff5f6d' : '';
    }
    if (pkgBar && typeof percent === 'number')
      pkgBar.style.width = Math.max(0, Math.min(100, percent)).toFixed(1) + '%';
    if (pkgPct && typeof percent === 'number')
      pkgPct.textContent = percent.toFixed(1) + '%';
    if (noteText && pkgNote) pkgNote.textContent = noteText;
    if (pkgSpeed) pkgSpeed.textContent = speedText || '';
  }

  function readSlice(file, start, end) {
    return new Promise(function (resolve, reject) {
      var reader = new FileReader();
      reader.onload = function () { resolve(reader.result); };
      reader.onerror = function () { reject(reader.error || new Error('read failed')); };
      reader.readAsArrayBuffer(file.slice(start, end));
    });
  }

  function pkgFail(message) {
    if (!pkgRelay) return;
    pkgRelay.running = false;
    pkgUi('Relay stopped', null, message, '', true);
  }

  function pkgFinish(state, error) {
    if (!pkgRelay) return;
    pkgRelay.running = false;
    if (state === 'installed') {
      pkgUi('Installed on the PS4', 100,
            'The package is on the home screen. You can close this tab.', '');
      flash('Package installed on the PS4');
    } else if (state === 'saved') {
      pkgUi('Saved to /data/pkg', 100,
            'The PS4 installer was unavailable, so the file was saved instead.', '');
      flash('Saved to /data/pkg');
    } else {
      pkgUi('Install failed', null, error || 'The console reported an error.', '', true);
    }
  }

  function pkgLoop() {
    if (!pkgRelay || !pkgRelay.running) return;
    var id = pkgRelay.id;

    fetch('api/stream-pull/' + id, { cache: 'no-store' })
      .then(function (r) { return r.json(); })
      .then(function (data) {
        if (!pkgRelay || !pkgRelay.running) return;

        if (data.ok === false) { pkgFail(data.error || 'The relay stopped'); return; }
        if (data.state === 'installed' || data.state === 'saved' || data.state === 'error') {
          pkgFinish(data.state, data.error);
          return;
        }
        if (!data.pending) { setTimeout(pkgLoop, 30); return; }

        var offset = data.start;
        var length = data.end - data.start + 1;

        readSlice(pkgRelay.file, data.start, data.end + 1).then(function (buffer) {
          return fetch('api/stream-push/' + id + '?token=' + data.token, {
            method: 'POST',
            headers: { 'Content-Type': 'application/octet-stream' },
            body: buffer
          });
        }).then(function (r) { return r.json(); }).then(function (res) {
          if (!pkgRelay || !pkgRelay.running) return;
          if (!res.ok) { pkgFail(res.error || 'The console rejected a chunk'); return; }

          pkgRelay.bytes += length;
          var elapsed = Math.max(0.001, (Date.now() - pkgRelay.started) / 1000);
          var percent = pkgRelay.file.size
            ? Math.min(100, pkgRelay.bytes * 100 / pkgRelay.file.size)
            : 0;
          var label = pkgRelay.mode === 'install'
            ? 'Streaming to the PS4'
            : 'Saving to /data/pkg';
          pkgUi(label, percent, pkgNote ? pkgNote.textContent : '', fmtSpeed(pkgRelay.bytes / elapsed));
          setTimeout(pkgLoop, 0);
        }).catch(function () {
          if (pkgRelay && pkgRelay.running) pkgFail('Could not read or send the package');
        });
      })
      .catch(function () {
        if (pkgRelay && pkgRelay.running) setTimeout(pkgLoop, 500);
      });
  }

  function startPkgInstall(file) {
    if (!file) return;
    if (!/\.pkg$/i.test(file.name)) {
      pkgUi('Choose a .pkg file', null, 'Only PS4 packages can be installed directly.', '', true);
      return;
    }
    if (pkgRelay && pkgRelay.running) {
      pkgUi('An install is already running', null, 'Wait for the current package to finish.', '', true);
      return;
    }

    pkgUi('Reading package header\u2026', 0,
          'Keep this tab open \u2014 the PS4 streams the package from this page.', '');

    readSlice(file, 0, Math.min(4096, file.size)).then(function (buffer) {
      var bytes = new Uint8Array(buffer), binary = '';
      for (var i = 0; i < bytes.length; i += 0x8000)
        binary += String.fromCharCode.apply(null, bytes.subarray(i, i + 0x8000));
      return fetch('api/stream-session', {
        method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({ filename: file.name, size: file.size, header_b64: btoa(binary) })
      });
    }).then(function (r) { return r.json(); }).then(function (data) {
      if (!data.ok) {
        pkgUi('Could not start', null, data.error || 'The PS4 rejected the package.', '', true);
        return;
      }

      pkgRelay = {
        id: data.session_id,
        file: file,
        running: true,
        bytes: 0,
        started: Date.now(),
        mode: data.mode
      };

      pkgUi(data.mode === 'install' ? 'Installing ' + file.name : 'Saving ' + file.name, 0,
            data.message, '');

      if (!pkgUnloadGuard && window.addEventListener) {
        pkgUnloadGuard = true;
        window.addEventListener('beforeunload', function (event) {
          if (pkgRelay && pkgRelay.running) {
            event.preventDefault();
            event.returnValue = '';
          }
        });
      }

      pkgLoop();
    }).catch(function () {
      pkgUi('Could not reach the PS4', null,
            'Check the console\u2019s address and that port 8080 is open.', '', true);
    });
  }

  function updatePkgStatus(data) {
    if (!pkgRelay) return;
    var streams = data.streams || [];
    for (var i = 0; i < streams.length; i++) {
      var stream = streams[i];
      if (stream.id !== pkgRelay.id) continue;

      if (stream.state === 'installed' || stream.state === 'saved') {
        pkgFinish(stream.state, stream.error);
        return;
      }
      if (stream.state === 'error') {
        pkgFinish('error', stream.error || stream.message);
        return;
      }
      if (!pkgRelay.running) return;

      if (stream.mode && stream.mode !== pkgRelay.mode)
        pkgRelay.mode = stream.mode;

      var label = stream.state === 'promoting'
        ? 'Installing on the PS4'
        : (stream.state === 'transferring' ? 'Streaming to the PS4' : 'Waiting for the PS4 installer');
      if (pkgState) pkgState.textContent = label;
      if (pkgBar) pkgBar.style.width = (stream.percent || 0) + '%';
      if (pkgPct) pkgPct.textContent = (stream.percent || 0).toFixed(1) + '%';
      if (stream.mode === 'save' && stream.message && pkgNote)
        pkgNote.textContent = stream.message;
    }
  }

  if (pkgDrop) {
    ['dragenter', 'dragover'].forEach(function (name) {
      pkgDrop.addEventListener(name, function (event) {
        event.preventDefault();
        pkgDrop.classList.add('over');
      });
    });
    ['dragleave', 'dragend', 'drop'].forEach(function (name) {
      pkgDrop.addEventListener(name, function (event) {
        event.preventDefault();
        pkgDrop.classList.remove('over');
      });
    });

    pkgDrop.addEventListener('drop', function (event) {
      if (event.dataTransfer && event.dataTransfer.files && event.dataTransfer.files.length)
        startPkgInstall(event.dataTransfer.files[0]);
    });
    pkgDrop.addEventListener('click', function (event) {
      if (pkgPick && (event.target === pkgPick || pkgPick.contains(event.target))) return;
      if (event.target === pkgInput) return;
      if (pkgInput) pkgInput.click();
    });
  }

  if (pkgPick && pkgInput) {
    pkgPick.addEventListener('click', function (event) {
      event.stopPropagation();
      pkgInput.click();
    });
    pkgInput.addEventListener('change', function () {
      if (pkgInput.files && pkgInput.files.length)
        startPkgInstall(pkgInput.files[0]);
      pkgInput.value = '';
    });
  }

  // Dropping a file anywhere else must not navigate away from the dashboard.
  if (window.addEventListener) {
    ['dragover', 'drop'].forEach(function (name) {
      window.addEventListener(name, function (event) {
        if (event.target !== (pkgDrop || null)) event.preventDefault();
      });
    });
  }

  function refresh() {
    fetch('api/status', { cache: 'no-store' })
      .then(function (r) { return r.json(); })
      .then(function (data) {
        updateStorage(data);
        updatePkgStatus(data);
        // Do not repaint while a refresh form or a focused hot-refresh input is
        // open: it would steal focus mid-typing. The next poll catches up.
        if (!anyRefreshOpen() && hotFocused === null) render(data.jobs || []);
        else lastJobs = data.jobs || [];
      })
      .catch(function () {});
  }

  var filesHost = document.getElementById('files');
  var filesPath = document.getElementById('files-path');

  function refreshFiles() {
    fetch('api/files', { cache: 'no-store' })
      .then(function (r) { return r.json(); })
      .then(function (data) {
        if (filesPath) {
          // A sandboxed PS4 may hide both counters; never print "· 0 B free".
          var pathText = '· ' + (data.path || '');
          if (data.free > 0)
            pathText += ' · ' + fmtBytes(data.free) + ' free' +
                        (data.total ? ' of ' + fmtBytes(data.total) : '');
          filesPath.textContent = pathText;
        }
        if (!filesHost) return;

        if (!data.ok) {
          filesHost.innerHTML = '<div class="job"><div class="name" style="color:#ff5f6d">' +
            esc(data.error || 'cannot read folder') + '</div></div>';
          return;
        }
        if (!data.files || !data.files.length) {
          filesHost.innerHTML = '<div class="job"><div class="name">No saved files yet</div>' +
            '<div class="meta"><span>Finished downloads appear here</span></div></div>';
          return;
        }

        var html = '';
        for (var i = 0; i < data.files.length; i++) {
          var f = data.files[i];
          var action = '';
          // Every .log file is viewable (v1.0.33): oribusdm.log, the PRX status
          // log and the injection breadcrumbs all open in a new tab.
          var fileName = String(f.name);
          if (!f.sidecar && /\.log$/i.test(fileName)) {
            var logHref = fileName.toLowerCase() === 'oribusdm.log'
              ? 'api/log'
              : 'api/log?file=' + encodeURIComponent(fileName);
            action += '<a class="mini" href="' + logHref + '" target="_blank" rel="noopener">View</a>';
          }
          if (f.active) {
            action += '<span class="badge active">ACTIVE</span>' +
              '<button class="mini danger" type="button" data-cancel-del="' + esc(f.name) +
              '">Cancel &amp; delete</button>';
          } else {
            if (f.orphan) action += '<span class="badge orphan">ORPHAN .state</span>';
            if (f.package) {
              action += '<button class="mini primary" type="button" data-install="' +
                esc(f.name) + '">Install</button>';
            }
            action += '<button class="mini" type="button" data-del="' + esc(f.name) + '">Delete</button>';
          }
          html += '<div class="file">' +
            '<div class="fname">' + esc(f.name) + '</div>' +
            '<div class="fmeta">' + fmtBytes(f.size) +
              (f.full_size > f.size ? ' of ' + fmtBytes(f.full_size) : '') + '</div>' +
            action +
            '</div>';
        }
        filesHost.innerHTML = html;
      })
      .catch(function () {});
  }

  if (filesHost) {
    filesHost.addEventListener('click', function (event) {
      var installButton = event.target.closest('[data-install]');
      if (installButton) {
        var installName = installButton.getAttribute('data-install');
        var originalLabel = installButton.textContent;
        installButton.disabled = true;
        installButton.textContent = 'Queuing…';

        fetch('api/install', {
          method: 'POST',
          headers: { 'Content-Type': 'application/json' },
          body: JSON.stringify({ filename: installName })
        }).then(function (r) {
          return r.json().then(function (data) { return { status: r.status, data: data }; });
        }).then(function (result) {
          var data = result.data || {};
          if (!data.ok) {
            installButton.disabled = false;
            installButton.textContent = originalLabel;
            flash(data.error || 'Install failed', true);
            return;
          }
          installButton.textContent = 'Queued';
          flash('Installing ' + installName + '…');
          setTimeout(refreshFiles, 1600);
        }).catch(function () {
          installButton.disabled = false;
          installButton.textContent = originalLabel;
          flash('Could not reach the PS4', true);
        });
        return;
      }

      var cancelButton = event.target.closest('[data-cancel-del]');
      if (cancelButton) {
        var cancelName = cancelButton.getAttribute('data-cancel-del');
        if (!window.confirm('Cancel the active download and delete ' + cancelName +
                            ' from the PS4? The partial file and its .state are removed.')) return;

        fetch('api/files/delete', {
          method: 'POST',
          headers: { 'Content-Type': 'application/json' },
          body: JSON.stringify({ name: cancelName, cancel: true })
        }).then(function (r) { return r.json(); })
          .then(function (data) {
            if (data.ok) {
              flash('Cancelling ' + cancelName + ' — it is removed as the workers stop');
              refreshFiles();
              refresh();
            } else {
              flash(data.error || 'Cancel failed', true);
            }
          })
          .catch(function () { flash('Could not reach the PS4', true); });
        return;
      }

      var button = event.target.closest('[data-del]');
      if (!button) return;

      var name = button.getAttribute('data-del');
      if (!window.confirm('Delete ' + name + ' from the PS4? This cannot be undone.')) return;

      fetch('api/files/delete', {
        method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({ name: name })
      }).then(function (r) { return r.json(); })
        .then(function (data) {
          if (data.ok) {
            flash('Deleted ' + name);
            refreshFiles();
            refresh();
          } else {
            flash(data.error || 'Delete failed', true);
          }
        })
        .catch(function () { flash('Could not reach the PS4', true); });
    });
  }

  function submitRefresh(id, form) {
    var url = (form.querySelector('.r-url').value || '').trim();
    if (!/^https?:\/\//i.test(url)) { flash('Paste the fresh http(s) URL', true); return; }

    var payload = {
      id: Number(id),
      url: url,
      referer: (form.querySelector('.r-ref').value || '').trim(),
      cookie: (form.querySelector('.r-cookie').value || '').trim()
    };

    fetch('api/refresh', {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify(payload)
    }).then(function (r) { return r.json(); })
      .then(function (data) {
        if (data.ok) {
          flash('Link refreshed — resuming from the saved bytes');
          delete refreshOpen[id];
          delete refreshDraft[id];
          refresh();
        } else {
          flash(data.error || 'Refresh failed', true);
        }
      })
      .catch(function () { flash('Could not reach the PS4', true); });
  }

  function submitHotRefresh(id, form) {
    var url = (form.querySelector('.hot-url').value || '').trim();
    if (!/^https?:\/\//i.test(url)) { flash('Paste the fresh http(s) URL', true); return; }

    fetch('api/hot-refresh', {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({ job_id: Number(id), url: url })
    }).then(function (r) { return r.json(); })
      .then(function (data) {
        if (data.ok) {
          flash('Hot-refreshed — streams keep running at full speed');
          delete hotOpen[id];
          delete hotDraft[id];
          hotFocused = null;
          refresh();
        } else {
          flash(data.error || 'Hot refresh failed', true);
        }
      })
      .catch(function () { flash('Could not reach the PS4', true); });
  }

  // v1.0.25: Pause / Resume / Cancel from the browser, without the TV HUD.
  function submitControl(action, id) {
    var labels = { pause: 'Pause requested', resume: 'Resuming download',
                   cancel: 'Download cancelled' };
    fetch('api/' + action, {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({ job_id: Number(id) })
    }).then(function (r) {
      return r.json().then(function (data) { return { status: r.status, data: data }; });
    }).then(function (result) {
      var data = result.data || {};
      if (!data.ok) {
        flash(data.error || ('Could not ' + action + ' this job'), true);
        return;
      }
      flash(labels[action] || 'Updated');
      refresh();
    }).catch(function () { flash('Could not reach the PS4', true); });
  }

  jobsHost.addEventListener('click', function (event) {
    var control = event.target.closest('[data-control]');
    var toggle = event.target.closest('[data-refresh]');
    var send = event.target.closest('[data-send]');
    var freshButton = event.target.closest('[data-fresh]');
    if (freshButton) {
      var freshId = freshButton.getAttribute('data-fresh');
      var freshInput = document.getElementById('hot-' + freshId);
      if (freshInput) {
        if (freshInput.scrollIntoView) freshInput.scrollIntoView({ block: 'center' });
        freshInput.focus();
      }
      return;
    }

    var hotApply = event.target.closest('[data-hot-apply]');

    if (control) {
      if (!control.disabled)
        submitControl(control.getAttribute('data-control'), control.getAttribute('data-job'));
      return;
    }

    if (hotApply) {
      submitHotRefresh(hotApply.getAttribute('data-hot-apply'),
                       hotApply.closest('.hotrefresh'));
      return;
    }

    if (toggle) {
      var id = toggle.getAttribute('data-refresh');
      refreshOpen[id] = !refreshOpen[id];
      if (!refreshDraft[id]) refreshDraft[id] = {};
      render(lastJobs);
      return;
    }

    if (send) {
      submitRefresh(send.getAttribute('data-send'), send.closest('.refresh'));
    }
  });

  // Keep the URL draft while the queue repaints, and pause repaints while the
  // hot-refresh field has focus so a 2 s poll cannot steal the caret.
  jobsHost.addEventListener('focusin', function (event) {
    if (event.target.classList && event.target.classList.contains('hot-url'))
      hotFocused = event.target.getAttribute('data-hotdraft');
  });
  jobsHost.addEventListener('focusout', function (event) {
    if (event.target.classList && event.target.classList.contains('hot-url'))
      hotFocused = null;
  });

  jobsHost.addEventListener('input', function (event) {
    var hotId = event.target.getAttribute('data-hotdraft');
    if (hotId) {
      var hot = hotDraft[hotId] || (hotDraft[hotId] = {});
      hot.url = event.target.value;
      return;
    }

    var id = event.target.getAttribute('data-draft');
    if (!id) return;
    var draft = refreshDraft[id] || (refreshDraft[id] = {});
    if (event.target.classList.contains('r-url')) draft.url = event.target.value;
    else if (event.target.classList.contains('r-ref')) draft.referer = event.target.value;
    else if (event.target.classList.contains('r-cookie')) draft.cookie = event.target.value;
  });

  function submit() {
    var raw = textarea.value || '';
    var urls = raw.split(/[\s,]+/).filter(function (u) { return /^https?:\/\//i.test(u); });
    if (!urls.length) { flash('Paste at least one http(s) link', true); return; }
    send.disabled = true;
    fetch('api/add', {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({
        urls: urls,
        referer: refererInput ? refererInput.value.trim() : '',
        cookie: cookieInput ? cookieInput.value.trim() : ''
      })
    }).then(function (r) { return r.json(); })
      .then(function (data) {
        if (data.queued > 0) {
          flash('Queued ' + data.queued + ' download' + (data.queued === 1 ? '' : 's') + ' on the PS4');
          textarea.value = '';
        } else {
          flash('Nothing was queued', true);
        }
        refresh();
      })
      .catch(function () { flash('Could not reach the PS4', true); })
      .then(function () { send.disabled = false; });
  }

  // If the console rejected the last attempt with 401/403 the headers panel is
  // the fix - open it automatically for convenience.
  fetch('api/status', { cache: 'no-store' }).then(function (r) { return r.json(); })
    .then(function (data) {
      var jobs = data.jobs || [];
      for (var i = 0; i < jobs.length; i++) {
        if (/401|403/.test(jobs[i].error || '')) { advanced.open = true; break; }
      }
    }).catch(function () {});

  send.addEventListener('click', submit);
  var CLIPBOARD_BLOCKED = 'Clipboard blocked on HTTP — press Cmd+V inside the box';

  paste.addEventListener('click', function () {
    // Plain HTTP on a LAN is not a secure context: navigator.clipboard is
    // undefined or rejects outright, so never depend on it.
    try {
      if (navigator.clipboard && typeof navigator.clipboard.readText === 'function') {
        navigator.clipboard.readText().then(function (text) {
          if (text) {
            textarea.value = textarea.value ? textarea.value + '\n' + text : text;
          } else {
            textarea.focus();
            flash(CLIPBOARD_BLOCKED);
          }
        }).catch(function () {
          textarea.focus();
          flash(CLIPBOARD_BLOCKED);
        });
        return;
      }
    } catch (error) {
      // fall through to the manual hint
    }

    textarea.focus();
    flash(CLIPBOARD_BLOCKED);
  });

  textarea.addEventListener('keydown', function (e) {
    if ((e.metaKey || e.ctrlKey) && e.key === 'Enter') submit();
  });

  refresh();
  refreshFiles();
  setInterval(refresh, 2000);
  setInterval(refreshFiles, 3000);
})();
</script>
</body>
</html>
)HTML";

std::string replace_all(std::string value, const std::string &needle, const std::string &replacement)
{
    if (needle.empty())
        return value;
    size_t pos = 0;
    while ((pos = value.find(needle, pos)) != std::string::npos)
    {
        value.replace(pos, needle.size(), replacement);
        pos += replacement.size();
    }
    return value;
}

struct HttpRequest
{
    std::string method;
    std::string path;
    std::string headers;
    std::string body;
};

bool send_all(int fd, const void *data, size_t length)
{
    const char *bytes = static_cast<const char *>(data);
    size_t sent = 0;
    while (sent < length)
    {
        const ssize_t rc = send(fd, bytes + sent, length - sent, 0);
        if (rc <= 0)
        {
            if (rc < 0 && errno == EINTR)
                continue;
            return false;
        }
        sent += static_cast<size_t>(rc);
    }
    return true;
}

void send_response(int fd, int status, const char *status_text, const char *content_type,
                   const std::string &body)
{
    char header[512];
    const int length = snprintf(header, sizeof(header),
                                "HTTP/1.1 %d %s\r\n"
                                "Content-Type: %s\r\n"
                                "Content-Length: %zu\r\n"
                                "Cache-Control: no-store\r\n"
                                "Access-Control-Allow-Origin: *\r\n"
                                "Connection: close\r\n"
                                "\r\n",
                                status, status_text, content_type, body.size());
    if (length <= 0)
        return;

    if (!send_all(fd, header, static_cast<size_t>(length)))
        return;
    if (!body.empty())
        send_all(fd, body.data(), body.size());
}

void send_json(int fd, int status, const char *status_text, const std::string &json)
{
    send_response(fd, status, status_text, "application/json; charset=utf-8", json);
}

bool parse_request(const std::string &raw, HttpRequest &request)
{
    const size_t line_end = raw.find("\r\n");
    if (line_end == std::string::npos)
        return false;

    const std::string request_line = raw.substr(0, line_end);
    const size_t first_space = request_line.find(' ');
    if (first_space == std::string::npos)
        return false;
    const size_t second_space = request_line.find(' ', first_space + 1);
    if (second_space == std::string::npos)
        return false;

    request.method = request_line.substr(0, first_space);
    request.path = request_line.substr(first_space + 1, second_space - first_space - 1);
    request.body.clear();

    const size_t body_start = raw.find("\r\n\r\n");
    const std::string head = raw.substr(0, body_start == std::string::npos ? raw.size()
                                                                         : body_start + 4);
    request.headers = head;

    if (body_start != std::string::npos)
        request.body = raw.substr(body_start + 4);

    // Only the header block is lowercased: a 1 MiB binary stream-push body must
    // not be copied and case-folded for every request.
    const std::string lowered = to_lower(head);

    size_t content_length = 0;
    const size_t length_pos = lowered.find("content-length:");
    if (length_pos != std::string::npos)
    {
        const size_t value_start = length_pos + 15;
        content_length = static_cast<size_t>(strtoull(head.c_str() + value_start, nullptr, 10));
        if (content_length > kMaxServerRequestBytes)
            content_length = kMaxServerRequestBytes;
        if (request.body.size() > content_length)
            request.body.resize(content_length);
    }

    return true;
}

} // namespace

// ---------------------------------------------------------------------------
// POST /api/pause | /api/resume | /api/cancel
//
// The parsing/status-code/JSON rules live in control_api.hpp so they can be
// unit tested on the host; this adapter is the only console-specific part.
// ---------------------------------------------------------------------------
namespace {

class EngineControlBackend final : public ControlBackend
{
public:
    explicit EngineControlBackend(IdmEngine *engine) : engine_(engine) {}

    bool job_info(uint64_t id, JobInfo &out) const override
    {
        return engine_ != nullptr && engine_->job_info(id, out);
    }

    void pause(uint64_t id) override
    {
        if (engine_ != nullptr)
            engine_->pause(id);
    }

    void resume(uint64_t id) override
    {
        if (engine_ != nullptr)
            engine_->resume(id);
    }

    void cancel(uint64_t id) override
    {
        if (engine_ != nullptr)
            engine_->cancel(id);
    }

private:
    IdmEngine *engine_;
};

const char *http_status_text(int status)
{
    switch (status)
    {
    case 200: return "OK";
    case 400: return "Bad Request";
    case 404: return "Not Found";
    case 409: return "Conflict";
    case 503: return "Service Unavailable";
    default:  return "Internal Server Error";
    }
}

} // namespace

// ---------------------------------------------------------------------------
// Impl
// ---------------------------------------------------------------------------
struct WebPasteServer::Impl : public std::enable_shared_from_this<WebPasteServer::Impl>
{
    int listen_fd = -1;
    uint16_t port = 8080;
    IdmEngine *engine = nullptr;
    oribus::Thread acceptor;
    std::atomic<bool> running{false};
    std::atomic<uint64_t> accepted{0};
    mutable std::mutex error_mutex;
    std::string error;

    void set_error(const std::string &value)
    {
        std::lock_guard<std::mutex> lock(error_mutex);
        error = value;
    }

    std::string get_error() const
    {
        std::lock_guard<std::mutex> lock(error_mutex);
        return error;
    }

    // -----------------------------------------------------------------------
    // Direct PKG install (browser drag & drop -> BGFT)
    // -----------------------------------------------------------------------
    // Per-session console-side state: the fallback file descriptor, the BGFT
    // task id. The pure session state machine lives in stream_bridge.hpp.
    struct StreamExtras
    {
        mutable std::mutex mutex;
        int save_fd = -1;
        std::string save_path;
        std::atomic<int32_t> task_id{0};

        ~StreamExtras() { close_save_file(); }

        void close_save_file()
        {
            std::lock_guard<std::mutex> guard(mutex);
            if (save_fd >= 0)
            {
                fsync(save_fd);
                close(save_fd);
                save_fd = -1;
            }
        }
    };

    PackageInstaller installer;
    StreamSessionRegistry sessions;
    mutable std::mutex extras_mutex;
    std::map<std::string, std::shared_ptr<StreamExtras>> extras;
    std::atomic<int> active_workers{0};

    std::shared_ptr<StreamExtras> extras_for(const std::string &id) const
    {
        std::lock_guard<std::mutex> guard(extras_mutex);
        const auto it = extras.find(id);
        return it == extras.end() ? nullptr : it->second;
    }

    // v1.0.26: hand a saved .pkg to BGFT. Shared by POST /api/install and the
    // engine's Auto-Install hook; PackageInstaller serialises its own calls.
    bool install_saved_package(const std::string &path, SavedInstallResult &result)
    {
        result = SavedInstallResult();
        result.path = path;
        result.filename = path_basename(path);

        if (path.empty() || !file_exists(path))
        {
            result.error = "file not found";
            return false;
        }

        PkgHeaderInfo pkg;
        std::string error;
        if (!read_saved_pkg_header(path, pkg, error))
        {
            result.error = error;
            return false;
        }

        result.title_id = pkg.title_id;

        if (!installer.initialize(error))
        {
            result.error = error.empty() ? "PS4 installer unavailable" : error;
            return false;
        }

        int32_t task_id = 0;
        if (!installer.install_saved_pkg(pkg, path, task_id, error))
        {
            result.error = error.empty() ? "could not start the PS4 install task" : error;
            return false;
        }

        result.ok = true;
        result.task_id = task_id;
        return true;
    }

    // Drop per-session state whose StreamSession was already evicted (the
    // registry keeps at most kStreamMaxSessions entries).
    void prune_extras()
    {
        const std::vector<std::shared_ptr<StreamSession>> live = sessions.snapshot();
        std::lock_guard<std::mutex> guard(extras_mutex);

        for (auto it = extras.begin(); it != extras.end();)
        {
            bool found = false;
            for (const auto &session : live)
            {
                if (session->id() == it->first)
                {
                    found = true;
                    break;
                }
            }
            if (found)
                ++it;
            else
                it = extras.erase(it);
        }
    }

    // Run a blocking stream relay on its own thread: the accept loop must stay
    // free so the browser can pull/push while BGFT's GET is in progress.
    bool spawn_worker(std::function<void()> work)
    {
        active_workers.fetch_add(1);

        auto self = shared_from_this();
        auto thread = std::make_shared<oribus::Thread>();
        const bool started = thread->start("oribus-stream", [self, thread, work]() {
            try
            {
                work();
            }
            catch (...)
            {
                boot_log_note("stream worker threw");
            }
            self->active_workers.fetch_sub(1);
        });

        if (!started)
        {
            active_workers.fetch_sub(1);
            boot_log_note("could not start a stream worker");
            return false;
        }
        thread->detach();
        return true;
    }

    // Storage + save-destination fields shared by /api/status and /api/target.
    std::string status_extra_json() const
    {
        const StorageInfo internal = storage_info(kDataDir);
        const std::string usb_path = usb_mount_point();
        const bool usb_available = !usb_path.empty();
        StorageInfo usb;
        if (usb_available)
            usb = storage_info(usb_path);

        // The readout omits "unavailable" / "0 B free": an unusable probe only
        // names the destination, while a mounted stick without counters shows
        // its mount instead of a fabricated number.
        const StorageReadout readout =
            storage_readout(internal, usb, usb_available, usb_path);

        std::string json = "\"target\":\"" +
                           json_escape(engine ? engine->target() : std::string(kDataDir)) + "\"";
        json += ",\"usb_available\":";
        json += usb_available ? "true" : "false";
        json += ",\"usb_path\":\"" + json_escape(usb_path) + "\"";
        json += ",\"storage_diag\":\"" + json_escape(storage_diag()) + "\"";
        json += ",\"storage\":{\"internal\":{";
        json += "\"ok\":" + std::string(readout.internal_ok ? "true" : "false");
        json += ",\"free\":" + std::to_string(internal.free_bytes);
        json += ",\"total\":" + std::to_string(internal.total_bytes);
        json += ",\"mount\":\"" + json_escape(internal.mount) + "\"";
        json += ",\"detail\":\"" + json_escape(readout.internal_detail) + "\"}";
        json += ",\"usb\":{";
        json += "\"ok\":" + std::string(readout.usb_ok ? "true" : "false");
        json += ",\"free\":" + std::to_string(usb.free_bytes);
        json += ",\"total\":" + std::to_string(usb.total_bytes);
        json += ",\"mount\":\"" + json_escape(usb.mount) + "\"";
        json += ",\"detail\":\"" + json_escape(readout.usb_detail) + "\"}}";
        json += "," + auto_install_settings_json(engine != nullptr &&
                                                 engine->auto_install_packages());
        return json;
    }

    // Find a live (queued/downloading) job that owns `name`, or 0.
    uint64_t live_job_for(const std::string &name) const
    {
        if (!engine || name.empty())
            return 0;

        for (const JobInfo &job : engine->jobs())
        {
            if (!job_is_live(job.state))
                continue;

            const std::string basename = path_basename(job.path);
            if (job.filename == name || basename == name)
                return job.id;
        }
        return 0;
    }

    std::string jobs_json() const
    {
        std::string json = "{\"jobs\":[";
        if (!engine)
        {
            json += "],";
            json += status_extra_json();
            json += ",";
            json += streams_json();
            json += "}";
            return json;
        }

        const std::vector<JobInfo> jobs = engine->jobs();
        bool first = true;
        for (const auto &job : jobs)
        {
            if (!first)
                json += ',';
            first = false;

            json += job_status_json(job);
        }
        json += "],";
        json += status_extra_json();
        json += ",";
        json += streams_json();
        json += "}";
        return json;
    }

    // Live install sessions for /api/status. Folds one BGFT progress poll in so
    // the UI can move through transferring -> promoting -> installed.
    std::string streams_json() const
    {
        const std::vector<std::shared_ptr<StreamSession>> list = sessions.snapshot();

        std::string json = "\"streams\":[";
        bool first = true;

        for (const auto &session : list)
        {
            if (!first)
                json += ',';
            first = false;

            const std::string id = session->id();
            const std::shared_ptr<StreamExtras> extra = extras_for(id);

            if (session->mode() == StreamMode::Install && extra != nullptr &&
                extra->task_id.load() > 0 && !session->terminal())
            {
                const StreamProgressHint hint = installer.poll(extra->task_id.load());
                const StreamState state =
                    stream_state_from_hint(hint, session->transferred(), session->size());
                session->merge_progress(state, hint.transferred);
            }

            json += "{\"id\":\"" + json_escape(id) + "\"";
            json += ",\"name\":\"" + json_escape(session->filename()) + "\"";
            json += ",\"title\":\"" + json_escape(session->title()) + "\"";
            json += ",\"content_id\":\"" + json_escape(session->content_id()) + "\"";
            json += ",\"version\":\"" + json_escape(session->version()) + "\"";
            json += ",\"mode\":\"" + std::string(stream_mode_name(session->mode())) + "\"";
            json += ",\"state\":\"" + std::string(stream_state_name(session->state())) + "\"";
            json += ",\"size\":" + std::to_string(session->size());
            json += ",\"transferred\":" + std::to_string(session->transferred());
            json += ",\"percent\":" + std::to_string(session->percent());
            json += ",\"message\":\"" + json_escape(session->message()) + "\"";
            json += ",\"error\":\"" + json_escape(session->error()) + "\"";
            json += ",\"save_path\":\"" + json_escape(session->save_path()) + "\"";
            json += "}";
        }

        json += "]";
        return json;
    }

    // -- Direct install: session creation -----------------------------------
    struct InstallAttempt
    {
        std::atomic<int> state{0};   // 0 pending, 1 install, 2 save, 3 failed
    };

    // BGFT unavailable or refused the registration: write the same browser-fed
    // chunks to /data/pkg instead of /user/app.
    bool begin_save_fallback(const std::shared_ptr<StreamSession> &session,
                             const std::shared_ptr<StreamExtras> &extra,
                             const std::string &filename, const std::string &reason)
    {
        make_dirs(kDataDir);
        const std::string save_path = stream_fallback_path(
            kDataDir, filename, [](const std::string &path) { return file_exists(path); });

        const int save_fd = open(save_path.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0666);
        if (save_fd < 0)
        {
            const std::string error = "cannot create " + save_path;
            session->set_error(error);
            ORIBUS_LOG_ERROR("[install] %s", error.c_str());
            return false;
        }

        {
            std::lock_guard<std::mutex> guard(extra->mutex);
            extra->save_fd = save_fd;
            extra->save_path = save_path;
        }

        session->set_mode(StreamMode::Save);
        session->set_save_path(save_path);
        session->set_save_sink([extra](uint64_t offset, const uint8_t *data, size_t length,
                                       std::string &sink_error) -> bool {
            std::lock_guard<std::mutex> guard(extra->mutex);
            if (extra->save_fd < 0)
            {
                sink_error = "fallback file is closed";
                return false;
            }

            size_t written = 0;
            while (written < length)
            {
                const ssize_t rc = pwrite(extra->save_fd, data + written, length - written,
                                          static_cast<off_t>(offset + written));
                if (rc < 0)
                {
                    if (errno == EINTR)
                        continue;
                    sink_error = "write failed (errno " + std::to_string(errno) + ")";
                    return false;
                }
                if (rc == 0)
                {
                    sink_error = "short write";
                    return false;
                }
                written += static_cast<size_t>(rc);
            }
            return true;
        });

        session->set_message(stream_install_unavailable_message(reason, save_path));
        ORIBUS_LOG_WARN("[install] %s", session->message().c_str());
        boot_log_note("[install] BGFT unavailable, falling back to %s", save_path.c_str());
        return true;
    }

    void handle_stream_session(int fd, const HttpRequest &request)
    {
        const std::string raw_name = extract_json_string(request.body, "filename");
        const long long requested_size = extract_json_number(request.body, "size", -1);
        const std::string header_b64 = extract_json_string(request.body, "header_b64");

        std::string error;
        if (raw_name.empty())
            error = "missing filename";
        else if (!stream_ends_with_pkg(raw_name))
            error = "only .pkg files can be installed directly";
        else if (requested_size < static_cast<long long>(0x1000) ||
                 requested_size > (256LL << 30))
            error = "invalid package size";

        std::string header;
        if (error.empty())
        {
            bool base64_ok = false;
            header = base64_decode(header_b64, &base64_ok);
            if (!base64_ok || header.size() < 0x88)
                error = "package header is missing or malformed";
            else if (header.size() > kStreamHeaderBytes * 2)
                error = "package header is too large";
        }

        PkgHeaderInfo pkg;
        if (error.empty())
        {
            pkg = parse_pkg_header(reinterpret_cast<const uint8_t *>(header.data()),
                                   header.size(), static_cast<uint64_t>(requested_size),
                                   raw_name);
            if (!pkg.valid)
                error = pkg.error;
        }

        if (!error.empty())
        {
            send_json(fd, 400, "Bad Request",
                      "{\"ok\":false,\"error\":\"" + json_escape(error) + "\"}");
            return;
        }

        const std::string filename = sanitize_filename(raw_name);

        auto session = sessions.create(filename, static_cast<uint64_t>(requested_size),
                                       StreamMode::Install);
        if (session == nullptr)
        {
            send_json(fd, 429, "Too Many Requests",
                      "{\"ok\":false,\"error\":\"too many active installs; wait for one to finish\"}");
            return;
        }
        prune_extras();

        auto extra = std::make_shared<StreamExtras>();
        {
            std::lock_guard<std::mutex> guard(extras_mutex);
            extras[session->id()] = extra;
        }

        session->set_pkg_metadata(pkg.title, pkg.content_id, pkg.title_id, pkg.version);

        const std::string stream_url = "http://127.0.0.1:" + std::to_string(port) +
                                       "/stream/" + session->id() + "/" + filename;

        std::string install_error;
        auto attempt = std::make_shared<InstallAttempt>();
        bool registering = false;

        if (installer.initialize(install_error))
        {
            // Registration is done off the accept thread: BGFT may probe the
            // loopback URL while starting the task, and that probe has to be
            // served by this same accept loop.
            auto self = shared_from_this();
            const PkgHeaderInfo pkg_copy = pkg;
            const std::string filename_copy = filename;

            registering = spawn_worker([self, session, extra, pkg_copy, stream_url, filename_copy,
                                        attempt]() {
                std::string registration_error;
                int32_t task = 0;

                if (self->installer.register_and_start(pkg_copy, stream_url, task,
                                                       registration_error))
                {
                    extra->task_id.store(task);
                    session->set_message(
                        "Installing on the PS4 - keep this tab open until it finishes.");
                    ORIBUS_LOG_INFO("[install] BGFT streaming %s from %s", filename_copy.c_str(),
                                    stream_url.c_str());
                    // v1.0.25: one toast when a browser drop actually hands the
                    // package to the console's installer.
                    notify("OribusDM: installing " + filename_copy);
                    attempt->state.store(1);
                }
                else if (!self->begin_save_fallback(session, extra, filename_copy,
                                                    registration_error))
                {
                    attempt->state.store(3);
                }
                else
                {
                    attempt->state.store(2);
                }
            });

            if (registering)
                session->set_message("Registering with the PS4 installer...");
            else
                install_error = "could not start the registration worker";
        }

        if (!registering)
        {
            if (!begin_save_fallback(session, extra, filename, install_error))
            {
                send_json(fd, 500, "Internal Server Error",
                          "{\"ok\":false,\"error\":\"" + json_escape(session->error()) + "\"}");
                return;
            }
        }
        else
        {
            // Give the local BGFT IPC a short moment so the common case reports
            // the real mode in the response. The wait is deliberately small:
            // the accept loop must stay free to answer BGFT's loopback probe.
            for (int tick = 0; tick < 20 && attempt->state.load() == 0; ++tick)
                stream_sleep_ms(10);
        }

        const StreamMode response_mode = session->mode();
        const std::string message = session->message();

        if (attempt->state.load() == 3)
        {
            send_json(fd, 500, "Internal Server Error",
                      "{\"ok\":false,\"error\":\"" + json_escape(session->error()) + "\"}");
            return;
        }

        std::string json = "{\"ok\":true";
        json += ",\"session_id\":\"" + json_escape(session->id()) + "\"";
        json += ",\"stream_url\":\"" + json_escape(stream_url) + "\"";
        json += ",\"mode\":\"" + std::string(stream_mode_name(response_mode)) + "\"";
        json += ",\"title\":\"" + json_escape(pkg.title) + "\"";
        json += ",\"content_id\":\"" + json_escape(pkg.content_id) + "\"";
        json += ",\"version\":\"" + json_escape(pkg.version) + "\"";
        json += ",\"size\":" + std::to_string(pkg.package_size);
        json += ",\"message\":\"" + json_escape(message) + "\"";
        json += "}";
        send_json(fd, 200, "OK", json);
    }

    // -- Direct install: browser pull ---------------------------------------
    void handle_stream_pull(int fd, const std::string &id)
    {
        auto session = sessions.find(id);
        if (session == nullptr)
        {
            send_json(fd, 404, "Not Found", "{\"ok\":false,\"error\":\"unknown stream session\"}");
            return;
        }

        StreamTicket ticket;
        std::string error;
        const bool pending = session->next_pull(ticket, error);

        std::string json = "{\"ok\":";
        json += error.empty() ? "true" : "false";
        json += ",\"pending\":";
        json += pending ? "true" : "false";
        json += ",\"state\":\"" + std::string(stream_state_name(session->state())) + "\"";

        if (pending)
        {
            json += ",\"reader\":" + std::to_string(ticket.reader);
            json += ",\"token\":" + std::to_string(ticket.token);
            json += ",\"start\":" + std::to_string(ticket.start);
            json += ",\"end\":" + std::to_string(ticket.end);
        }

        if (!error.empty())
            json += ",\"error\":\"" + json_escape(error) + "\"";
        json += "}";
        send_json(fd, 200, "OK", json);
    }

    // -- Direct install: browser push ---------------------------------------
    void handle_stream_push(int fd, const std::string &id, const HttpRequest &request)
    {
        auto session = sessions.find(id);
        if (session == nullptr)
        {
            send_json(fd, 404, "Not Found", "{\"ok\":false,\"error\":\"unknown stream session\"}");
            return;
        }

        const std::string token_text = query_parameter(request.path, "token");
        char *end = nullptr;
        const unsigned long long token = strtoull(token_text.c_str(), &end, 10);
        if (token_text.empty() || end == nullptr || *end != '\0')
        {
            send_json(fd, 400, "Bad Request", "{\"ok\":false,\"error\":\"missing pull token\"}");
            return;
        }

        std::string error;
        if (!session->deliver(static_cast<uint64_t>(token), request.body, error))
        {
            send_json(fd, 400, "Bad Request",
                      "{\"ok\":false,\"error\":\"" + json_escape(error) + "\"}");
            return;
        }

        if (session->state() == StreamState::Saved)
        {
            const std::shared_ptr<StreamExtras> extra = extras_for(id);
            if (extra != nullptr)
                extra->close_save_file();
            ORIBUS_LOG_INFO("[install] saved %s to %s", session->filename().c_str(),
                            session->save_path().c_str());
            notify("OribusDM: saved " + session->filename() + " (BGFT unavailable)");
        }

        std::string json = "{\"ok\":true";
        json += ",\"state\":\"" + std::string(stream_state_name(session->state())) + "\"";
        json += ",\"transferred\":" + std::to_string(session->transferred());
        json += ",\"percent\":" + std::to_string(session->percent());
        json += "}";
        send_json(fd, 200, "OK", json);
    }

    // -- Direct install: HEAD advertise -------------------------------------
    void send_stream_head(int fd, const std::shared_ptr<StreamSession> &session)
    {
        const std::string header = stream_head_headers(session->size());
        send_all(fd, header.data(), header.size());
        shutdown(fd, SHUT_WR);
        close(fd);
    }

    // -- Direct install: BGFT GET relay -------------------------------------
    void serve_stream(int fd, const std::string &id, const std::string &range_header)
    {
        auto session = sessions.find(id);
        if (session == nullptr)
        {
            send_response(fd, 404, "Not Found", "text/plain; charset=utf-8",
                          "unknown stream session\n");
            close(fd);
            return;
        }

        const uint64_t size = session->size();
        uint64_t start = 0;
        uint64_t end = 0;
        bool partial = false;

        if (!parse_byte_range(range_header, size, start, end, partial))
        {
            char header[192];
            const int length = snprintf(
                header, sizeof(header),
                "HTTP/1.1 416 Range Not Satisfiable\r\n"
                "Content-Range: bytes */%llu\r\n"
                "Content-Length: 0\r\n"
                "Connection: close\r\n"
                "\r\n",
                static_cast<unsigned long long>(size));
            if (length > 0)
                send_all(fd, header, static_cast<size_t>(length));
            close(fd);
            return;
        }

        const uint64_t reader = session->open_reader(start, end);
        if (reader == 0)
        {
            send_response(fd, 416, "Range Not Satisfiable", "text/plain; charset=utf-8",
                          "range not available\n");
            close(fd);
            return;
        }

        // BGFT may pause between reads while it promotes the previous block.
        timeval send_timeout;
        send_timeout.tv_sec = 30;
        send_timeout.tv_usec = 0;
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &send_timeout, sizeof(send_timeout));

        const uint64_t total = end - start + 1;
        const std::string header = stream_get_headers(start, end, size, partial);

        uint64_t sent = 0;
        if (send_all(fd, header.data(), header.size()))
        {
            while (sent < total)
            {
                std::string chunk;
                uint64_t remaining = 0;
                const int rc = session->take_chunk(reader, chunk, remaining,
                                                   kStreamChunkTimeoutMs);
                if (rc != 1 || chunk.empty())
                    break;
                if (!send_all(fd, chunk.data(), chunk.size()))
                    break;
                sent += chunk.size();
            }
        }

        session->abort_reader(reader);

        if (sent < total)
        {
            ORIBUS_LOG_WARN("[install] stream %s relayed %llu of %llu bytes",
                            id.c_str(), static_cast<unsigned long long>(sent),
                            static_cast<unsigned long long>(total));
            session->set_message("The browser stopped feeding the installer; "
                                 "keep the tab open and drop the file again.");
        }

        shutdown(fd, SHUT_WR);
        close(fd);
    }

    void handle_client(int fd)
    {
        // v1.0.23: raw sockets we own get the same 1 MiB window + low-latency
        // request path that libSceHttp receives through its receive block.
        tune_tcp_socket(fd, kReceiveWindowBytes);

        timeval timeout;
        timeout.tv_sec = 3;          // short: the accept loop is single-threaded
        timeout.tv_usec = 0;
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));

        // Browsers split a request across packets: headers in the first one,
        // the JSON body in a second. RequestFramer keeps reading until the
        // headers are complete *and* every Content-Length body byte arrived.
        RequestFramer framer(kMaxServerRequestBytes);
        char buffer[2048];

        uint64_t deadline = now_ms() + 8000;
        bool body_deadline_extended = false;

        for (;;)
        {
            if (framer.complete())
                break;

            if (framer.oversized())
            {
                boot_log_note("paste server: request exceeded %zu bytes", kMaxServerRequestBytes);
                break;
            }

            // A stream-push body is one binary 1 MiB chunk; give it a longer
            // window than a JSON request (slow Wi-Fi must not abort an install).
            if (!body_deadline_extended && framer.headers_complete())
            {
                body_deadline_extended = true;
                if (starts_with(framer.data(), "POST /api/stream-push/"))
                {
                    deadline = now_ms() + 30000;
                    timeval body_timeout;
                    body_timeout.tv_sec = 15;
                    body_timeout.tv_usec = 0;
                    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &body_timeout, sizeof(body_timeout));
                }
            }

            if (now_ms() > deadline)
            {
                boot_log_note("paste server: request timed out after %zu bytes",
                              framer.data().size());
                break;
            }

            const ssize_t read_bytes = recv(fd, buffer, sizeof(buffer), 0);
            if (read_bytes < 0)
            {
                if (errno == EINTR)
                    continue;
                break;
            }
            if (read_bytes == 0)
                break;

            if (!framer.append(buffer, static_cast<size_t>(read_bytes)))
                break;
        }

        const std::string raw = framer.data();

        HttpRequest request;
        if (!parse_request(raw, request))
        {
            close(fd);
            return;
        }

        std::string path = request.path;
        const size_t query = path.find('?');
        if (query != std::string::npos)
            path = path.substr(0, query);

        // The stream bridge is the only route that must outlive this call: a
        // BGFT GET stays open for minutes while the browser feeds it, so it
        // runs on its own worker and owns the socket from here on.
        if (request.method == "GET" && starts_with(path, "/stream/"))
        {
            std::string id;
            std::string filename;
            if (!parse_stream_target(path, id, filename) || sessions.find(id) == nullptr)
            {
                send_response(fd, 404, "Not Found", "text/plain; charset=utf-8",
                              "unknown stream session\n");
                close(fd);
                return;
            }

            auto self = shared_from_this();
            const std::string range = header_value(request.headers, "range");
            if (!spawn_worker([self, fd, id, range]() { self->serve_stream(fd, id, range); }))
            {
                send_response(fd, 503, "Service Unavailable", "text/plain; charset=utf-8",
                              "no relay thread available\n");
                close(fd);
            }
            accepted.fetch_add(1);
            return;
        }

        if (request.method == "HEAD" && starts_with(path, "/stream/"))
        {
            std::string id;
            std::string filename;
            auto session = parse_stream_target(path, id, filename) ? sessions.find(id)
                                                                   : nullptr;
            if (session != nullptr)
            {
                send_stream_head(fd, session);
                return;
            }
            send_response(fd, 404, "Not Found", "text/plain; charset=utf-8",
                          "unknown stream session\n");
            close(fd);
            return;
        }

        if (request.method == "GET" && (path == "/" || path == "/index.html"))
        {
            std::string page = kPageHtml;
            std::string target = engine ? engine->target() : std::string(kDataDir);
            page = replace_all(page, "__TARGET__", target);
            page = replace_all(page, "__VERSION__", kAppVersion);
            send_response(fd, 200, "OK", "text/html; charset=utf-8", page);
        }
        else if (request.method == "GET" && path == "/api/status")
        {
            send_json(fd, 200, "OK", jobs_json());
        }
        else if (request.method == "GET" && path == "/api/health")
        {
            send_json(fd, 200, "OK", "{\"ok\":true,\"app\":\"OribusDM\",\"version\":\"" + std::string(kAppVersion) + "\"}");
        }
        else if (request.method == "POST" &&
                 (path == "/api/pause" || path == "/api/resume" || path == "/api/cancel"))
        {
            if (engine == nullptr)
            {
                send_json(fd, 503, "Service Unavailable",
                          "{\"ok\":false,\"error\":\"engine unavailable\"}");
            }
            else
            {
                EngineControlBackend backend(engine);
                ControlResponse response = handle_control_request(
                    path == "/api/pause" ? ControlAction::Pause
                                         : (path == "/api/resume" ? ControlAction::Resume
                                                                  : ControlAction::Cancel),
                    request.body, backend);

                if (response.status == 200)
                {
                    uint64_t job_id = 0;
                    std::string ignored;
                    JobInfo info;
                    if (parse_control_job_id(request.body, job_id, ignored) &&
                        engine->job_info(job_id, info))
                    {
                        const char *verb = path == "/api/pause"
                                               ? "paused"
                                               : (path == "/api/resume" ? "resuming" : "cancelled");
                        notify("OribusDM: " + std::string(verb) + " " + info.filename);
                        boot_log_note("[web] %s job %llu (%s)", verb,
                                      static_cast<unsigned long long>(job_id),
                                      info.filename.c_str());
                        ORIBUS_LOG_INFO("[web] %s job %llu (%s)", verb,
                                        static_cast<unsigned long long>(job_id),
                                        info.filename.c_str());
                    }
                }

                send_json(fd, response.status, http_status_text(response.status),
                          response.body);
            }
        }
        else if (request.method == "GET" && path == kLogEndpointPath)
        {
            // One-click log viewer: the last 64 KiB of oribusdm.log by default.
            // v1.0.33: ?file=<name> opens any .log in the save folder (the PRX
            // status and injection breadcrumb logs included). Only a safe
            // basename ending in .log is accepted.
            const std::string requested = query_parameter(request.path, "file");
            std::string log_path = kLogPath;
            if (!requested.empty())
            {
                const std::string directory =
                    engine ? engine->target() : std::string(kDataDir);
                if (!is_safe_file_name(requested) || !saved_file_is_log(requested))
                {
                    send_response(fd, 400, "Bad Request", kLogContentType,
                                  "not a viewable log file\n");
                    return;
                }
                log_path = path_join(directory, requested);
            }
            const std::string body = log_tail_body(log_path);
            send_response(fd, 200, "OK", kLogContentType, body);
        }
        else if (request.method == "POST" && path == "/api/stream-session")
        {
            handle_stream_session(fd, request);
        }
        else if (request.method == "GET" && starts_with(path, "/api/stream-pull/"))
        {
            handle_stream_pull(fd, path.substr(std::string("/api/stream-pull/").size()));
        }
        else if (request.method == "POST" && starts_with(path, "/api/stream-push/"))
        {
            handle_stream_push(fd, path.substr(std::string("/api/stream-push/").size()), request);
        }
        else if (request.method == "POST" && path == "/api/add")
        {
            const std::vector<std::string> urls = extract_http_urls(request.body);

            // Optional browser session headers (DevTools copy/paste).
            const std::string referer = extract_json_string(request.body, "referer");
            const std::string cookie = extract_json_string(request.body, "cookie");

            int queued = 0;
            int rejected = 0;

            for (const std::string &url : urls)
            {
                if (engine && engine->enqueue(url, std::string(), referer, cookie) != 0)
                    ++queued;
                else
                    ++rejected;
            }

            std::string json = "{\"ok\":";
            json += queued > 0 ? "true" : "false";
            json += ",\"queued\":" + std::to_string(queued);
            json += ",\"rejected\":" + std::to_string(rejected) + "}";

            if (queued > 0 && engine)
                notify("OribusDM: " + std::to_string(queued) + " link(s) queued from the web");

            send_json(fd, 200, "OK", json);
        }
        else if (request.method == "POST" && path == "/api/install")
        {
            // v1.0.26: one-click install of a package already in a save folder.
            const SavedPkgResolution resolved = resolve_saved_pkg_request(request.body);
            if (resolved.status != 0)
            {
                send_json(fd, resolved.status, http_status_text(resolved.status),
                          "{\"ok\":false,\"error\":\"" + json_escape(resolved.error) + "\"}");
            }
            else
            {
                SavedInstallResult result;
                if (install_saved_package(resolved.path, result))
                {
                    std::string json = "{\"ok\":true,\"title_id\":\"" +
                                       json_escape(result.title_id) + "\"";
                    json += ",\"task_id\":" + std::to_string(result.task_id);
                    json += ",\"filename\":\"" + json_escape(result.filename) + "\"";
                    json += ",\"path\":\"" + json_escape(result.path) + "\"}";

                    notify("OribusDM: Installing " + result.filename + "...");
                    boot_log_note("[install] web saved-pkg install %s (task %d)",
                                  result.path.c_str(), result.task_id);
                    ORIBUS_LOG_INFO("[install] web saved-pkg install %s (task %d)",
                                    result.path.c_str(), result.task_id);
                    send_json(fd, 200, "OK", json);
                }
                else
                {
                    send_json(fd, 500, "Internal Server Error",
                              "{\"ok\":false,\"error\":\"" +
                                  json_escape(result.error.empty() ? "install failed"
                                                                   : result.error) +
                                  "\"}");
                }
            }
        }
        else if (request.method == "POST" &&
                 (path == "/api/settings" || path == "/api/auto-install"))
        {
            bool enabled = false;
            std::string error;
            if (!parse_auto_install_toggle(request.body, enabled, error))
            {
                send_json(fd, 400, "Bad Request",
                          "{\"ok\":false,\"error\":\"" + json_escape(error) + "\"}");
            }
            else if (engine == nullptr)
            {
                send_json(fd, 503, "Service Unavailable",
                          "{\"ok\":false,\"error\":\"engine unavailable\"}");
            }
            else
            {
                const bool persisted = engine->set_auto_install_packages(enabled);
                std::string json = "{\"ok\":true,\"persisted\":";
                json += persisted ? "true" : "false";
                json += ",\"auto_install_pkgs\":";
                json += enabled ? "true" : "false";
                json += "," + auto_install_settings_json(enabled) + "}";
                send_json(fd, 200, "OK", json);
            }
        }
        else if (request.method == "POST" && path == "/api/refresh")
        {
            const long long job_id = extract_json_number(request.body, "id", -1);
            const std::string new_url = extract_json_string(request.body, "url");
            const std::string referer = extract_json_string(request.body, "referer");
            const std::string cookie = extract_json_string(request.body, "cookie");

            bool ok = false;
            std::string error;

            if (job_id <= 0)
                error = "missing job id";
            else if (new_url.empty())
                error = "missing url";
            else if (!engine)
                error = "engine unavailable";
            else
                ok = engine->refresh_url(static_cast<uint64_t>(job_id), new_url, referer, cookie);

            if (!ok && error.empty())
                error = "job is not paused, failed, or link-expired";

            if (ok)
                notify("OribusDM: link refreshed, resuming download");

            std::string json = "{\"ok\":";
            json += ok ? "true" : "false";
            if (!ok)
                json += ",\"error\":\"" + json_escape(error) + "\"";
            json += "}";
            send_json(fd, 200, "OK", json);
        }
        else if (request.method == "POST" &&
                 (path == "/api/hot-refresh" || path == "/api/hot_refresh"))
        {
            const HotRefreshRequest hot = parse_hot_refresh_request(request.body);

            bool ok = false;
            std::string error;

            if (hot.job_id == 0)
                error = "missing job id";
            else if (hot.url.empty())
                error = "missing url";
            else if (!engine)
                error = "engine unavailable";
            else
                ok = engine->hot_refresh_url(hot.job_id, hot.url, hot.referer, hot.cookie,
                                             error);

            if (!ok && error.empty())
                error = "job is not downloading or link-expired";

            // Report the latch/stream count so the caller can tell a successful
            // in-place swap from a job that had already settled.
            int active_streams = 0;
            bool link_expired = false;
            if (engine)
            {
                JobInfo info;
                if (engine->job_info(hot.job_id, info))
                {
                    active_streams = info.active_streams;
                    link_expired = info.link_expired;
                }
            }

            if (ok)
                notify("OribusDM: link hot-refreshed mid-download");

            send_json(fd, 200, "OK",
                      hot_refresh_response_json(ok, link_expired, active_streams, error));
        }
        else if (request.method == "GET" && path == "/api/files")
        {
            const std::string directory = engine ? engine->target() : std::string(kDataDir);
            const std::vector<JobInfo> jobs =
                engine ? engine->jobs() : std::vector<JobInfo>();
            const std::vector<std::string> active = active_file_names(jobs);
            const FileListing listing =
                list_saved_files(directory, active, active_file_progress(jobs));

            std::string json = "{\"ok\":" + std::string(listing.ok ? "true" : "false");
            json += ",\"path\":\"" + json_escape(directory) + "\"";
            json += ",\"free\":" + std::to_string(listing.free_bytes);
            json += ",\"total\":" + std::to_string(listing.total_bytes);
            if (!listing.ok)
                json += ",\"error\":\"" + json_escape(listing.error) + "\"";

            json += ",\"files\":[";
            for (size_t i = 0; i < listing.files.size(); ++i)
            {
                const SavedFile &file = listing.files[i];
                if (i > 0)
                    json += ',';
                json += "{\"name\":\"" + json_escape(file.name) + "\"";
                json += ",\"size\":" + std::to_string(file.size);
                json += ",\"full_size\":" + std::to_string(file.full_size);
                json += ",\"active\":" + std::string(file.active ? "true" : "false");
                json += ",\"package\":" + std::string(file.package ? "true" : "false");
                json += ",\"archive\":" + std::string(file.archive ? "true" : "false");
                json += ",\"sidecar\":" + std::string(file.sidecar ? "true" : "false");
                json += ",\"orphan\":" + std::string(file.orphan ? "true" : "false");
                json += "}";
            }
            json += "]}";

            send_json(fd, 200, "OK", json);
        }
        else if (request.method == "POST" && path == "/api/files/delete")
        {
            const std::string name = extract_json_string(request.body, "name");
            const bool cancel_first = extract_json_bool(request.body, "cancel", false);
            const std::string directory = engine ? engine->target() : std::string(kDataDir);
            const std::vector<std::string> active =
                engine ? active_file_names(engine->jobs()) : std::vector<std::string>();

            std::string error;
            bool ok = false;
            bool cancelled = false;

            if (name.empty())
            {
                error = "missing file name";
            }
            else if (name_in_list(active, name) || cancel_first)
            {
                // A live job cannot be unlinked underneath its workers: cancel
                // it and let the engine close the descriptors and remove both
                // the partial file and its sidecar as it finalises.
                const uint64_t id = live_job_for(name);
                if (id != 0)
                {
                    engine->cancel(id);
                    // Drop the (now cancelled) queue entry too: this action is
                    // "cancel and delete", not "cancel and keep a cancelled row".
                    engine->remove(id);
                    ok = true;
                    cancelled = true;
                    boot_log_note("[files] web cancel+delete %s/%s (job %llu)",
                                  directory.c_str(), name.c_str(),
                                  static_cast<unsigned long long>(id));
                    ORIBUS_LOG_INFO("[files] web cancel+delete %s/%s", directory.c_str(), name.c_str());
                    notify("OribusDM: cancelled " + name);
                }
                else if (!name_in_list(active, name))
                {
                    // Nothing live owns it any more: ordinary delete.
                    ok = delete_saved_file(directory, name, active, error);
                }
                else
                {
                    error = "download is still active";
                }
            }
            else
            {
                ok = delete_saved_file(directory, name, active, error);
            }

            std::string json = "{\"ok\":" + std::string(ok ? "true" : "false");
            json += ",\"cancelled\":" + std::string(cancelled ? "true" : "false");
            if (!ok)
                json += ",\"error\":\"" + json_escape(error) + "\"";
            json += "}";
            send_json(fd, 200, "OK", json);
        }
        else if (request.method == "POST" && path == "/api/target")
        {
            const std::string dir = extract_json_string(request.body, "dir");
            const std::string want = normalized_dir(dir);
            const std::string usb = usb_mount_point();
            const bool is_data = (want == normalized_dir(kDataDir));
            const bool is_usb = (want == normalized_dir(kUsbDir) ||
                                 want == normalized_dir(kUsbDir2) ||
                                 (!usb.empty() && want == normalized_dir(usb)));

            std::string error;
            bool ok = false;

            if (!engine)
                error = "engine unavailable";
            else if (!is_data && !is_usb)
                error = "unsupported save directory";
            else if (is_usb && usb.empty())
                error = "USB storage is not connected";
            else
            {
                const std::string target = is_usb ? usb : std::string(kDataDir);
                engine->set_target(target);
                ok = true;
                boot_log_note("[web] save destination -> %s", target.c_str());
                ORIBUS_LOG_INFO("[web] save destination -> %s", target.c_str());
            }

            std::string json = "{\"ok\":" + std::string(ok ? "true" : "false");
            json += ",\"target\":\"" +
                    json_escape(engine ? engine->target() : std::string(kDataDir)) + "\"";
            if (!ok)
                json += ",\"error\":\"" + json_escape(error) + "\"";
            json += "}";
            send_json(fd, 200, "OK", json);
        }
        else if (request.method == "OPTIONS")
        {
            send_response(fd, 204, "No Content", "text/plain", "");
        }
        else if (path == "/favicon.ico")
        {
            send_response(fd, 204, "No Content", "text/plain", "");
        }
        else
        {
            send_json(fd, 404, "Not Found", "{\"ok\":false,\"error\":\"not found\"}");
        }

        shutdown(fd, SHUT_WR);
        close(fd);
        accepted.fetch_add(1);
    }

    void accept_loop()
    {
        while (running.load())
        {
            fd_set read_set;
            FD_ZERO(&read_set);
            FD_SET(listen_fd, &read_set);

            timeval timeout;
            timeout.tv_sec = 0;
            timeout.tv_usec = 250 * 1000;

            const int ready = select(listen_fd + 1, &read_set, nullptr, nullptr, &timeout);
            if (!running.load())
                break;
            if (ready <= 0)
                continue;

            sockaddr_in client;
            socklen_t client_length = sizeof(client);
            const int client_fd = accept(listen_fd, reinterpret_cast<sockaddr *>(&client), &client_length);
            if (client_fd < 0)
            {
                if (errno == EINTR)
                    continue;
                sceKernelUsleep(100 * 1000);
                continue;
            }

            handle_client(client_fd);
        }
    }
};

// ---------------------------------------------------------------------------
// WebPasteServer
// ---------------------------------------------------------------------------
WebPasteServer::WebPasteServer() : impl_(std::make_shared<Impl>()) {}

WebPasteServer::~WebPasteServer()
{
    stop();
}

bool WebPasteServer::start(uint16_t port, IdmEngine &engine)
{
    if (impl_->running.load())
        return true;

    impl_->engine = &engine;
    impl_->port = port;
    impl_->set_error("");

    // A restart must not resurrect relays or fallback files from the previous
    // run; their sockets are gone and the fds are stale.
    impl_->sessions.abort_all();
    {
        std::lock_guard<std::mutex> guard(impl_->extras_mutex);
        impl_->extras.clear();
    }

    const int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
    {
        impl_->set_error("socket() failed");
        return false;
    }

    int reuse = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

    sockaddr_in address;
    memset(&address, 0, sizeof(address));
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_ANY);
    address.sin_port = htons(port);

    if (bind(fd, reinterpret_cast<sockaddr *>(&address), sizeof(address)) != 0)
    {
        char message[128];
        snprintf(message, sizeof(message), "port %u is unavailable (errno %d)",
                 static_cast<unsigned>(port), errno);
        boot_log_note("WebPasteServer bind failed: %s", message);
        impl_->set_error(message);
        close(fd);
        return false;
    }

    if (listen(fd, kListenBacklog) != 0)
    {
        boot_log_note("WebPasteServer listen failed (errno %d)", errno);
        impl_->set_error("listen() failed");
        close(fd);
        return false;
    }

    impl_->listen_fd = fd;
    impl_->running.store(true);
    const bool started = impl_->acceptor.start("oribus-web", [this]() {
        try
        {
            impl_->accept_loop();
        }
        catch (const std::exception &error)
        {
            boot_log_note("paste server thread aborted: %s", error.what());
            impl_->set_error(std::string("server thread aborted: ") + error.what());
        }
    });

    if (!started)
    {
        impl_->running.store(false);
        close(fd);
        impl_->listen_fd = -1;
        impl_->set_error("could not start the server thread");
        return false;
    }

    boot_log_note("paste server listening on port %u", static_cast<unsigned>(port));
    ORIBUS_LOG_INFO("paste server listening on http://%s:%u",
                    local_ip_address().empty() ? "0.0.0.0" : local_ip_address().c_str(),
                    static_cast<unsigned>(port));
    return true;
}

void WebPasteServer::stop()
{
    if (!impl_ || !impl_->running.load())
        return;

    impl_->running.store(false);

    // Unblock every relay waiter (BGFT GET workers and fallback saves) before
    // the acceptor is joined, otherwise a chunk timeout would keep the process
    // alive for up to 30 s.
    impl_->sessions.abort_all();

    impl_->acceptor.join();

    for (int attempt = 0; attempt < 240 && impl_->active_workers.load() > 0; ++attempt)
        sceKernelUsleep(25 * 1000);

    if (impl_->active_workers.load() > 0)
        ORIBUS_LOG_WARN("[web] %d stream worker(s) still running at shutdown",
                        impl_->active_workers.load());

    if (impl_->listen_fd >= 0)
    {
        close(impl_->listen_fd);
        impl_->listen_fd = -1;
    }
}

bool WebPasteServer::running() const
{
    return impl_ && impl_->running.load();
}

uint16_t WebPasteServer::port() const
{
    return impl_ ? impl_->port : 0;
}

std::string WebPasteServer::last_error() const
{
    return impl_ ? impl_->get_error() : std::string();
}

uint64_t WebPasteServer::accepted_count() const
{
    return impl_ ? impl_->accepted.load() : 0;
}

std::string WebPasteServer::display_url() const
{
    if (!impl_ || !impl_->running.load())
        return std::string();

    const std::string ip = local_ip_address();
    if (ip.empty())
        return std::string();

    char buffer[64];
    snprintf(buffer, sizeof(buffer), "http://%s:%u", ip.c_str(),
             static_cast<unsigned>(impl_->port));
    return buffer;
}

bool WebPasteServer::install_saved_package(const std::string &path,
                                            SavedInstallResult &result)
{
    if (!impl_)
    {
        result = SavedInstallResult();
        result.path = path;
        result.filename = path_basename(path);
        result.error = "server unavailable";
        return false;
    }

    return impl_->install_saved_package(path, result);
}

} // namespace oribus
