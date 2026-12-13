/* OribusDM - PS4 download manager
 * web_paste_server.cpp - POSIX socket HTTP server + responsive "paste link" UI.
 */
#include "web_paste_server.hpp"

#include "boot_log.hpp"
#include "file_manager.hpp"
#include "http_request_framer.hpp"
#include "http_util.hpp"
#include "idm_engine.hpp"
#include "job_locks.hpp"
#include "log_tail.hpp"
#include "oribus.hpp"
#include "thread_util.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <exception>
#include <vector>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <orbis/libkernel.h>

namespace oribus {

namespace {

constexpr size_t kMaxRequestBytes = 32 * 1024;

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
  .card {
    background: linear-gradient(180deg, var(--panel) 0%, var(--panel-2) 100%);
    border: 1px solid var(--line); border-radius: 16px; padding: 16px;
    box-shadow: 0 12px 32px rgba(0,0,0,.35);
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
  .devicecard { margin-top: 14px; display: flex; flex-wrap: wrap; gap: 12px;
    align-items: center; justify-content: space-between; padding: 12px 16px; }
  .storage { color: var(--muted); font-size: 13px; line-height: 1.5; }
  .storage b { color: var(--text); font-weight: 600; }
  .saveto { display: flex; align-items: center; gap: 6px; font-size: 13px; color: var(--muted); }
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

  <div class="card devicecard">
    <div class="storage" id="storage">Storage: checking&hellip;</div>
    <div class="saveto">
      <span>Save to</span>
      <button class="seg" type="button" data-dir="/data/pkg">/data/pkg</button>
      <button class="seg" type="button" data-dir="/mnt/usb0" id="usb-btn">/mnt/usb0</button>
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
  var storageEl = document.getElementById('storage');
  var usbBtn = document.getElementById('usb-btn');
  var hintTarget = document.getElementById('hint-target');
  var footTarget = document.getElementById('foot-target');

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
          : (j.error ? '<div class="meta"><span style="color:#ff5f6d">' + esc(j.error) + '</span></div>' : ''));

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

  function updateStorage(data) {
    var storage = data.storage || {};
    var internal = storage.internal || {};
    var usb = storage.usb || {};
    var target = data.target || '';

    if (hintTarget) hintTarget.textContent = target;
    if (footTarget) footTarget.textContent = target;

    if (storageEl) {
      var text = '<b>Internal</b> ' + (internal.ok
        ? fmtBytes(internal.free) + ' free of ' + fmtBytes(internal.total)
        : 'unavailable');
      if (data.usb_available) {
        text += ' &middot; <b>USB</b> ' + (usb.ok
          ? fmtBytes(usb.free) + ' free of ' + fmtBytes(usb.total)
          : 'unavailable');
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

  function refresh() {
    fetch('api/status', { cache: 'no-store' })
      .then(function (r) { return r.json(); })
      .then(function (data) {
        updateStorage(data);
        // Do not repaint while a refresh form is open: it would steal focus
        // mid-typing. The next poll after it closes catches up.
        if (!anyRefreshOpen()) render(data.jobs || []);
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
          filesPath.textContent = '· ' + (data.path || '') + ' · ' +
            fmtBytes(data.free) + ' free' +
            (data.total ? ' of ' + fmtBytes(data.total) : '');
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
          // The application log is the first thing to open when a download
          // misbehaves: one click shows it in a new tab via GET /api/log.
          if (!f.sidecar && String(f.name).toLowerCase() === 'oribusdm.log') {
            action += '<a class="mini" href="api/log" target="_blank" rel="noopener">View</a>';
          }
          if (f.active) {
            action += '<span class="badge active">ACTIVE</span>' +
              '<button class="mini danger" type="button" data-cancel-del="' + esc(f.name) +
              '">Cancel &amp; delete</button>';
          } else {
            if (f.orphan) action += '<span class="badge orphan">ORPHAN .state</span>';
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

  jobsHost.addEventListener('click', function (event) {
    var toggle = event.target.closest('[data-refresh]');
    var send = event.target.closest('[data-send]');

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

  jobsHost.addEventListener('input', function (event) {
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

    const std::string lowered = to_lower(raw);
    const size_t body_start = raw.find("\r\n\r\n");
    if (body_start != std::string::npos)
        request.body = raw.substr(body_start + 4);

    size_t content_length = 0;
    const size_t length_pos = lowered.find("content-length:");
    if (length_pos != std::string::npos)
    {
        const size_t value_start = length_pos + 15;
        content_length = static_cast<size_t>(strtoull(raw.c_str() + value_start, nullptr, 10));
        if (content_length > kMaxRequestBytes)
            content_length = kMaxRequestBytes;
        if (request.body.size() > content_length)
            request.body.resize(content_length);
    }

    return true;
}

} // namespace

// ---------------------------------------------------------------------------
// Impl
// ---------------------------------------------------------------------------
struct WebPasteServer::Impl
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

    // Storage + save-destination fields shared by /api/status and /api/target.
    std::string status_extra_json() const
    {
        const StorageInfo internal = storage_info(kDataDir);
        const std::string usb_path = usb_mount_point();
        const bool usb_available = !usb_path.empty();
        StorageInfo usb;
        if (usb_available)
            usb = storage_info(usb_path);

        std::string json = "\"target\":\"" +
                           json_escape(engine ? engine->target() : std::string(kDataDir)) + "\"";
        json += ",\"usb_available\":";
        json += usb_available ? "true" : "false";
        json += ",\"usb_path\":\"" + json_escape(usb_path) + "\"";
        json += ",\"storage\":{\"internal\":{";
        json += "\"ok\":" + std::string(internal.ok ? "true" : "false");
        json += ",\"free\":" + std::to_string(internal.free_bytes);
        json += ",\"total\":" + std::to_string(internal.total_bytes);
        json += ",\"mount\":\"" + json_escape(internal.mount) + "\"}";
        json += ",\"usb\":{";
        json += "\"ok\":" + std::string(usb.ok ? "true" : "false");
        json += ",\"free\":" + std::to_string(usb.free_bytes);
        json += ",\"total\":" + std::to_string(usb.total_bytes);
        json += ",\"mount\":\"" + json_escape(usb.mount) + "\"}}";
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

            json += "{\"id\":" + std::to_string(job.id);
            json += ",\"name\":\"" + json_escape(job.filename) + "\"";
            json += ",\"state\":\"" + std::string(job_state_name(job.state)) + "\"";
            json += ",\"done\":" + std::to_string(job.done);
            json += ",\"total\":" + std::to_string(job.total);
            json += ",\"speed\":" + std::to_string(static_cast<long long>(job.speed_bps));
            json += ",\"connections\":" + std::to_string(job.connections);
            json += ",\"error\":\"" + json_escape(job.error) + "\"";
            json += "}";
        }
        json += "],";
        json += status_extra_json();
        json += "}";
        return json;
    }

    void handle_client(int fd)
    {
        timeval timeout;
        timeout.tv_sec = 3;          // short: the accept loop is single-threaded
        timeout.tv_usec = 0;
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));

        // Browsers split a request across packets: headers in the first one,
        // the JSON body in a second. RequestFramer keeps reading until the
        // headers are complete *and* every Content-Length body byte arrived.
        RequestFramer framer;
        char buffer[2048];

        const uint64_t deadline = now_ms() + 8000;

        for (;;)
        {
            if (framer.complete())
                break;

            if (framer.oversized())
            {
                boot_log_note("paste server: request exceeded %zu bytes", RequestFramer::kMaxRequestBytes);
                break;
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
        else if (request.method == "GET" && path == kLogEndpointPath)
        {
            // One-click log viewer: the last 64 KiB of /data/pkg/oribusdm.log,
            // served as plain text so the browser renders it directly.
            const std::string body = log_tail_body(kLogPath);
            send_response(fd, 200, "OK", kLogContentType, body);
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
WebPasteServer::WebPasteServer() : impl_(new Impl()) {}

WebPasteServer::~WebPasteServer()
{
    stop();
    delete impl_;
}

bool WebPasteServer::start(uint16_t port, IdmEngine &engine)
{
    if (impl_->running.load())
        return true;

    impl_->engine = &engine;
    impl_->port = port;
    impl_->set_error("");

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

    impl_->acceptor.join();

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

} // namespace oribus
