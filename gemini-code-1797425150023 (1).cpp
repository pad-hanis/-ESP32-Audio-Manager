#include <WiFi.h>
#include <WebServer.h>
#include <pgmspace.h>

static const char* AP_SSID = "AUREN";
static const char* AP_PASS = "auren123";

WebServer server(80);

static const char INDEX_HTML[] PROGMEM = R"rawliteral(
<!DOCTYPE html>
<html lang="fa" dir="rtl">
<head>
  <meta charset="UTF-8" />
  <meta name="viewport" content="width=device-width, initial-scale=1.0" />
  <title>AUREN Audio Systems</title>
  <style>
    :root {
      --bg-page: #060908;
      --bg-panel: #121716;
      --bg-card: #1d2624;
      --bg-card-2: #161d1b;
      --accent-teal: #0b6e5f;
      --accent-gold: #e5b85c;
      --accent-purple: #7e57c2;
      --accent-pink: #8c1d56;
      --text-main: #f4f7f6;
      --text-sub: #9aa8a4;
      --line: rgba(255, 255, 255, 0.12);
    }

    * {
      box-sizing: border-box;
      margin: 0;
      padding: 0;
      -webkit-tap-highlight-color: transparent;
    }

    body {
      background: var(--bg-page);
      color: var(--text-main);
      font-family: -apple-system, BlinkMacSystemFont, "Segoe UI", Roboto, sans-serif;
      min-height: 100vh;
      display: flex;
      justify-content: center;
      padding: 10px;
    }

    /* Responsive container: compact mobile frame on phones, wider dashboard on desktop */
    .app-root {
      width: 100%;
      max-width: 460px;
      min-height: 820px;
      background: var(--bg-panel);
      border: 1px solid var(--line);
      border-radius: 34px;
      overflow: hidden;
      display: flex;
      flex-direction: column;
      box-shadow: 0 20px 50px rgba(0, 0, 0, 0.7);
    }

    @media (min-width: 900px) {
      .app-root {
        max-width: 1040px;
        border-radius: 24px;
      }
    }

    /* Splash Screen */
    .splash-screen {
      min-height: 820px;
      background: #040605;
      display: flex;
      flex-direction: column;
      align-items: center;
      justify-content: center;
      text-align: center;
      padding: 32px 20px;
      gap: 12px;
      cursor: pointer;
    }

    .splash-brand {
      font-family: Georgia, "Times New Roman", serif;
      font-size: clamp(2rem, 6vw, 3.2rem);
      letter-spacing: 0.3em;
      color: #c2c8c5;
    }

    .splash-sub {
      color: #8f9894;
      letter-spacing: 0.1em;
      font-size: 0.95rem;
    }

    .splash-slogan {
      color: #87908c;
      font-size: 1rem;
      margin-bottom: 18px;
    }

    .welcome-row {
      display: inline-flex;
      align-items: baseline;
      gap: 2px;
      font-size: 1.5rem;
      color: #10b981;
    }

    .dot-anim {
      display: inline-block;
      animation: dotWave 1.4s infinite ease-in-out;
    }

    .dot-anim:nth-child(2) { animation-delay: 0.2s; }
    .dot-anim:nth-child(3) { animation-delay: 0.4s; }

    @keyframes dotWave {
      0%, 60%, 100% { transform: translateY(0); }
      30% { transform: translateY(-8px); }
    }

    /* Glass Top Header + 6-Segment Volume (0..500%) */
    .glass-header {
      position: sticky;
      top: 0;
      z-index: 25;
      background: rgba(18, 25, 23, 0.78);
      backdrop-filter: blur(14px);
      -webkit-backdrop-filter: blur(14px);
      border-bottom: 1px solid var(--line);
      padding: 12px 16px;
      display: flex;
      flex-direction: column;
      gap: 10px;
    }

    .header-top-line {
      display: flex;
      align-items: center;
      justify-content: space-between;
      gap: 8px;
      flex-wrap: wrap;
    }

    .live-clock {
      font-family: Georgia, "Times New Roman", serif;
      color: var(--accent-gold);
      font-weight: 700;
      font-size: 1rem;
    }

    .header-brand {
      font-family: Georgia, "Times New Roman", serif;
      letter-spacing: 0.22em;
      font-size: 1rem;
    }

    .vol-block {
      display: flex;
      flex-direction: column;
      gap: 5px;
    }

    .vol-meta {
      display: flex;
      justify-content: space-between;
      align-items: center;
      font-size: 0.8rem;
      color: var(--text-sub);
    }

    .vol-warn {
      color: #fb923c;
      font-size: 0.76rem;
    }

    .vol-track-wrap {
      position: relative;
      height: 22px;
      display: flex;
      align-items: center;
    }

    .vol-six-grid {
      position: absolute;
      inset: 5px 0;
      display: grid;
      grid-template-columns: repeat(6, 1fr);
      gap: 3px;
      pointer-events: none;
    }

    .vol-part {
      border-radius: 5px;
      background: rgba(255, 255, 255, 0.14);
      border: 1px solid rgba(255, 255, 255, 0.12);
    }

    .vol-part.orange-zone {
      border-color: rgba(249, 115, 22, 0.65);
    }

    .vol-part.red-zone {
      border-color: rgba(239, 68, 68, 0.75);
    }

    input[type="range"].vol-input {
      position: relative;
      z-index: 2;
      width: 100%;
      accent-color: var(--accent-gold);
      cursor: pointer;
    }

    .nav-strip {
      display: flex;
      gap: 6px;
      overflow-x: auto;
    }

    .nav-pill {
      background: var(--bg-card-2);
      color: var(--text-sub);
      border: 1px solid var(--line);
      border-radius: 10px;
      padding: 6px 11px;
      font-size: 0.8rem;
      cursor: pointer;
      white-space: nowrap;
    }

    .nav-pill.active {
      background: var(--accent-teal);
      color: #ffffff;
      font-weight: 700;
    }

    .page-view {
      display: none;
      padding: 16px;
      flex: 1;
      flex-direction: column;
      gap: 14px;
    }

    .page-view.active {
      display: flex;
    }

    @media (min-width: 900px) {
      .desktop-split {
        display: grid;
        grid-template-columns: 1.15fr 1fr;
        gap: 16px;
        align-items: start;
      }
    }

    /* Circular Clock Widget in Home */
    .clock-dial-card {
      background: var(--bg-card);
      border: 1px solid var(--line);
      border-radius: 22px;
      padding: 18px;
      display: flex;
      flex-direction: column;
      align-items: center;
      gap: 12px;
    }

    .dial-circle {
      width: 164px;
      height: 164px;
      border-radius: 50%;
      background: radial-gradient(circle at top, #1f2e2b, #0e1413 78%);
      border: 3px solid var(--accent-gold);
      display: flex;
      flex-direction: column;
      align-items: center;
      justify-content: center;
      gap: 4px;
      box-shadow: inset 0 0 20px rgba(0, 0, 0, 0.6);
    }

    .dial-time {
      font-family: Georgia, "Times New Roman", serif;
      font-size: 1.35rem;
      font-weight: 700;
      color: var(--accent-gold);
    }

    .slim-strip {
      background: var(--bg-card);
      border: 1px solid var(--line);
      border-radius: 12px;
      padding: 8px 12px;
      display: flex;
      justify-content: space-between;
      align-items: center;
      font-size: 0.82rem;
    }

    .menu-btn {
      width: 100%;
      background: var(--accent-teal);
      color: #ffffff;
      border: none;
      border-radius: 18px;
      padding: 14px 18px;
      font-size: 1.15rem;
      display: flex;
      align-items: center;
      justify-content: space-between;
      cursor: pointer;
    }

    .card {
      background: var(--bg-card);
      border: 1px solid var(--line);
      border-radius: 16px;
      padding: 14px;
      display: flex;
      flex-direction: column;
      gap: 10px;
    }

    .banner {
      border-radius: 18px;
      padding: 12px 16px;
      display: flex;
      align-items: center;
      justify-content: space-between;
      gap: 10px;
    }

    .banner-song { background: linear-gradient(135deg, #062f26, #0a4b44); }
    .banner-sd { background: linear-gradient(135deg, #6f6207, #483f05); }
    .banner-prog { background: linear-gradient(135deg, #8c1d56, #4e1030); }
    .banner-pl { background: linear-gradient(135deg, #3c1c3b, #241023); }

    .cover-box {
      width: 150px;
      height: 150px;
      border-radius: 50%;
      border: 3px solid var(--accent-gold);
      background: radial-gradient(circle, #253330, #101615);
      display: flex;
      align-items: center;
      justify-content: center;
      text-align: center;
      padding: 12px;
      font-weight: 700;
      color: var(--accent-gold);
      margin: 0 auto;
    }

    .cover-box.spin {
      animation: spinSlow 8s linear infinite;
    }

    @keyframes spinSlow {
      from { transform: rotate(0deg); }
      to { transform: rotate(360deg); }
    }

    .btn-row {
      display: flex;
      flex-wrap: wrap;
      gap: 8px;
      justify-content: center;
      align-items: center;
    }

    .btn {
      border: none;
      border-radius: 11px;
      padding: 8px 13px;
      font-size: 0.85rem;
      font-weight: 600;
      cursor: pointer;
    }

    .btn-gold { background: var(--accent-gold); color: #161105; }
    .btn-teal { background: #14b8a6; color: #041210; }
    .btn-pink { background: #ec4899; color: #ffffff; }
    .btn-ghost { background: rgba(255, 255, 255, 0.08); color: #ffffff; border: 1px solid var(--line); }

    .list-stack {
      display: flex;
      flex-direction: column;
      gap: 8px;
    }

    .row-card {
      background: var(--bg-card-2);
      border: 1px solid var(--line);
      border-radius: 14px;
      padding: 10px 12px;
      display: flex;
      align-items: center;
      justify-content: space-between;
      gap: 8px;
    }

    input[type="text"], input[type="number"], select {
      width: 100%;
      background: #101514;
      color: #ffffff;
      border: 1px solid var(--line);
      border-radius: 10px;
      padding: 8px 10px;
      font-size: 0.85rem;
    }

    .grid-2 {
      display: grid;
      grid-template-columns: 1fr 1fr;
      gap: 8px;
    }

    .chip-grid {
      display: grid;
      grid-template-columns: repeat(4, 1fr);
      gap: 6px;
    }

    .chip-btn {
      background: #111715;
      color: var(--text-sub);
      border: 1px solid var(--line);
      border-radius: 9px;
      padding: 6px 4px;
      font-size: 0.78rem;
      cursor: pointer;
      text-align: center;
    }

    .chip-btn.selected {
      background: var(--accent-pink);
      color: #ffffff;
      font-weight: 700;
    }

    /* Rotary knob (-15..+15) */
    .knob-box {
      display: flex;
      flex-direction: column;
      align-items: center;
      gap: 6px;
      background: #121817;
      border: 1px solid var(--line);
      border-radius: 14px;
      padding: 10px;
    }

    .knob-dial {
      width: 68px;
      height: 68px;
      border-radius: 50%;
      background: conic-gradient(from 0deg, var(--accent-gold), var(--accent-purple), var(--accent-gold));
      display: flex;
      align-items: center;
      justify-content: center;
      cursor: pointer;
    }

    .knob-cap {
      width: 52px;
      height: 52px;
      border-radius: 50%;
      background: #1c2422;
      display: flex;
      align-items: center;
      justify-content: center;
      font-size: 0.8rem;
      font-weight: 700;
      color: #ffffff;
    }

    .modal-bg {
      position: fixed;
      inset: 0;
      background: rgba(0, 0, 0, 0.72);
      display: none;
      align-items: center;
      justify-content: center;
      padding: 16px;
      z-index: 60;
    }

    .modal-bg.open { display: flex; }

    .modal-card {
      width: 100%;
      max-width: 400px;
      background: #1a2220;
      border: 1px solid var(--line);
      border-radius: 20px;
      padding: 16px;
      display: flex;
      flex-direction: column;
      gap: 10px;
      max-height: 88vh;
      overflow-y: auto;
    }

    .toast-bar {
      position: fixed;
      bottom: 14px;
      left: 50%;
      transform: translateX(-50%);
      background: #1e2826;
      color: #ffffff;
      border: 1px solid var(--accent-gold);
      border-radius: 12px;
      padding: 8px 14px;
      font-size: 0.84rem;
      display: none;
      z-index: 80;
    }

    .toast-bar.show { display: block; }
  </style>
</head>
<body>
  <div class="app-root">
    <!-- Splash -->
    <section id="splashScreen" class="splash-screen" onclick="openApp()">
      <div class="splash-brand">A U R E N</div>
      <div class="splash-sub">AUREN AUDIO SYSTEMS</div>
      <div class="splash-slogan">Sound &bull; Control &bull; Intelligence</div>
      <div class="welcome-row">
        <span>welcome</span>
        <span class="dot-anim">.</span>
        <span class="dot-anim">.</span>
        <span class="dot-anim">.</span>
      </div>
    </section>

    <!-- Main Interface -->
    <div id="mainApp" style="display:none; flex-direction:column; flex:1;">
      <header class="glass-header">
        <div class="header-top-line">
          <span class="live-clock" id="headerClock">12:00:00</span>
          <span class="header-brand" onclick="goView('home')" style="cursor:pointer;">A U R E N</span>
          <button class="btn btn-ghost" onclick="goView('settings')">&#9881;</button>
        </div>

        <div class="vol-block">
          <div class="vol-meta">
            <span>Volume (0-100% | 100-200% | 200-300% | max 500%)</span>
            <strong id="volReadout" style="color:var(--accent-gold);">100%</strong>
          </div>
          <div class="vol-track-wrap">
            <div class="vol-six-grid">
              <div class="vol-part" id="vp0"></div>
              <div class="vol-part" id="vp1"></div>
              <div class="vol-part" id="vp2"></div>
              <div class="vol-part" id="vp3"></div>
              <div class="vol-part orange-zone" id="vp4"></div>
              <div class="vol-part red-zone" id="vp5"></div>
            </div>
            <input type="range" class="vol-input" id="volRange" min="0" max="500" value="100" oninput="onVolChange(this.value)" />
          </div>
          <div class="vol-warn" id="volWarnText"></div>
        </div>

        <div class="nav-strip">
          <button class="nav-pill active" data-tab="home" onclick="goView('home')">Home</button>
          <button class="nav-pill" data-tab="song" onclick="goView('song')">song</button>
          <button class="nav-pill" data-tab="sd" onclick="goView('sd')">micro SD</button>
          <button class="nav-pill" data-tab="programs" onclick="goView('programs')">Programs</button>
          <button class="nav-pill" data-tab="playlists" onclick="goView('playlists')">play lists</button>
          <button class="nav-pill" data-tab="connection" onclick="goView('connection')">connection</button>
        </div>
      </header>

      <!-- Home -->
      <section id="view-home" class="page-view active">
        <div class="desktop-split">
          <div class="clock-dial-card">
            <div class="dial-circle">
              <span class="dial-time" id="dialClockText">12:00:00</span>
              <small style="color:var(--text-sub);" id="dialDateText">2026-12-16</small>
            </div>
            <div class="slim-strip" style="width:100%;">
              <span>Connection</span>
              <strong id="homeConnStrip" style="color:#34d399;">AUREN (192.168.4.1)</strong>
            </div>
            <div class="slim-strip" style="width:100%;">
              <span>Date</span>
              <strong id="homeDateStrip">2026-12-16</strong>
            </div>
            <div class="slim-strip" style="width:100%;">
              <span>Songs &amp; Programs</span>
              <strong id="homeCountsStrip">4 songs &bull; 1 program</strong>
            </div>
          </div>

          <div class="list-stack">
            <button class="menu-btn" onclick="goView('song')">
              <span>&#9835; song</span>
              <span>&rsaquo;</span>
            </button>
            <button class="menu-btn" onclick="goView('playlists')">
              <span>&#9776; play lists</span>
              <span>&rsaquo;</span>
            </button>
            <button class="menu-btn" style="background:var(--accent-pink);" onclick="goView('programs')">
              <span>&#9889; Programs</span>
              <span>&rsaquo;</span>
            </button>
            <button class="menu-btn" onclick="goView('connection')">
              <span>(()) connection</span>
              <span>&rsaquo;</span>
            </button>
          </div>
        </div>
      </section>

      <!-- Song -->
      <section id="view-song" class="page-view">
        <div class="banner banner-song">
          <div>
            <div style="font-size:1.2rem;font-weight:700;">&#9835; song</div>
            <small id="songBannerName" style="color:#b7e4dc;">fgftg.mp3</small>
          </div>
          <div class="btn-row">
            <button class="btn btn-ghost" onclick="openEqDetailsModal()">EQ / Loop / Info</button>
          </div>
        </div>

        <div class="card">
          <div class="cover-box" id="songCoverDisc">
            <span id="songCoverLabel">fgftg.mp3</span>
          </div>

          <div class="btn-row">
            <button class="btn btn-ghost" onclick="prevSong()" title="Previous">&#9198;</button>
            <button class="btn btn-gold" id="playIconBtn" onclick="togglePlayState()" title="Play/Pause">&#9654;</button>
            <button class="btn btn-ghost" onclick="nextSong()" title="Next">&#9197;</button>
            <button class="btn btn-ghost" onclick="openTrackDetailsModal(state.curSongIdx)" title="Details">&#8942;</button>
          </div>
        </div>

        <div class="list-stack" id="songListCards"></div>
      </section>

      <!-- Micro SD -->
      <section id="view-sd" class="page-view">
        <div class="banner banner-sd">
          <div>
            <div style="font-size:1.2rem;font-weight:700;">&#128193; micro SD</div>
            <small id="sdCurrentFolderLabel">Folder: /</small>
          </div>
          <button class="btn btn-gold" onclick="openSdAddChoice()">+</button>
        </div>

        <div class="card">
          <strong>Folders</strong>
          <div class="list-stack" id="sdFoldersList"></div>
        </div>

        <div class="card">
          <strong>Files</strong>
          <div class="list-stack" id="sdFilesList"></div>
        </div>
      </section>

      <!-- Programs -->
      <section id="view-programs" class="page-view">
        <div class="banner banner-prog">
          <div>
            <div style="font-size:1.2rem;font-weight:700;">Programs</div>
            <small>Alarm &amp; Relay 1..8 / Off</small>
          </div>
          <button class="btn btn-pink" onclick="openProgramEditor(null)">+</button>
        </div>

        <div class="list-stack" id="programsCards"></div>
      </section>

      <!-- Playlists -->
      <section id="view-playlists" class="page-view">
        <div class="banner banner-pl">
          <div>
            <div style="font-size:1.2rem;font-weight:700;">play lists</div>
            <small id="plActiveTitle">امام رضا</small>
          </div>
          <button class="btn btn-gold" onclick="openCreatePlaylistModal()">+</button>
        </div>

        <div class="card">
          <div class="grid-2">
            <select id="plSelectBox" onchange="onPlaylistSelect()"></select>
            <button class="btn btn-ghost" onclick="renameActivePlaylist()">Rename playlist</button>
          </div>
          <strong style="font-size:0.88rem;">Select songs for playlist:</strong>
          <div class="list-stack" id="plCheckboxList"></div>
        </div>
      </section>

      <!-- Connection -->
      <section id="view-connection" class="page-view">
        <div class="card">
          <strong>(()) Connected Devices</strong>
          <div class="list-stack" id="connectedDevicesList"></div>
        </div>

        <div class="card">
          <div class="grid-2">
            <label><input type="checkbox" id="wlEnabledChk" checked onchange="renderConnection()" /> Whitelist enabled</label>
            <label><input type="checkbox" id="blEnabledChk" checked onchange="renderConnection()" /> Blacklist enabled</label>
          </div>

          <div class="grid-2">
            <input type="text" id="devNameInput" placeholder="Device name (e.g. Poco Phone)" />
            <input type="text" id="devModelInput" placeholder="Model / MAC" />
          </div>

          <div class="grid-2">
            <button class="btn btn-teal" onclick="addDeviceToList('white')">+ Whitelist</button>
            <button class="btn btn-pink" onclick="addDeviceToList('black')">+ Blacklist</button>
          </div>

          <strong style="font-size:0.88rem;">Whitelist</strong>
          <div class="list-stack" id="whitelistCards"></div>

          <strong style="font-size:0.88rem;">Blacklist</strong>
          <div class="list-stack" id="blacklistCards"></div>
        </div>
      </section>

      <!-- Settings -->
      <section id="view-settings" class="page-view">
        <div class="card">
          <strong>&#9881; Settings</strong>
          <div class="grid-2">
            <input type="text" id="cfgDeviceName" value="AUREN" placeholder="Device / SSID" />
            <input type="text" id="cfgDevicePass" value="auren123" placeholder="Wi-Fi Password" />
          </div>
          <div class="grid-2">
            <input type="text" id="cfgManualDate" value="2026-12-16" placeholder="Date" />
            <input type="text" id="cfgManualTime" value="12:00:00" placeholder="Time" />
          </div>
          <div class="grid-2">
            <select id="cfgScreenTimeout">
              <option value="5m">Screen timeout: 5 min</option>
              <option value="10m">Screen timeout: 10 min</option>
              <option value="always">Always on (24/7)</option>
              <option value="night">Night off (22:00 - 07:00)</option>
            </select>
            <button class="btn btn-ghost" onclick="syncTimeFromPhone()">Sync phone clock</button>
          </div>
          <button class="btn btn-gold" onclick="applySettings()">Save settings</button>
        </div>
      </section>
    </div>
  </div>

  <div class="modal-bg" id="modalBg" onclick="closeModal()">
    <div class="modal-card" id="modalCard" onclick="event.stopPropagation()"></div>
  </div>

  <div class="toast-bar" id="toastBar"></div>

  <script>
    const state = {
      playing: false,
      curSongIdx: 0,
      vol: 100,
      loopCount: 1,
      bass: 0,
      mid: 0,
      treble: 0,
      dateStr: "2026-12-16",
      uptimeSec: 12 * 3600,
      currentFolder: "/",
      folders: ["/", "/Audio", "/Lectures"],
      songs: [
        { name: "fgftg.mp3", folder: "/", size: "4.1 MB" },
        { name: "py lists.mp3", folder: "/Audio", size: "3.4 MB" },
        { name: "song.mp3", folder: "/", size: "5.0 MB" },
        { name: "nnetin.mp3", folder: "/Lectures", size: "8.2 MB" }
      ],
      playlists: {
        "امام رضا": ["py lists.mp3", "song.mp3"]
      },
      activePlaylist: "امام رضا",
      programs: [
        {
          name: "Morning Alarm",
          time: "07:00",
          days: ["Sat", "Sun", "Mon", "Tue", "Wed"],
          vol: 100,
          relays: [1],
          relayOff: false,
          enabled: true
        }
      ],
      connectedDevices: [
        { name: "Poco X6", model: "Android / 9C:65:F9:11:02" },
        { name: "Work Laptop", model: "Windows / 24:4B:FE:77:90" }
      ],
      whitelist: [
        { name: "Poco X6", model: "Android / 9C:65:F9:11:02" }
      ],
      blacklist: []
    };

    function toast(msg) {
      const el = document.getElementById("toastBar");
      el.textContent = msg;
      el.classList.add("show");
      clearTimeout(window._t);
      window._t = setTimeout(() => el.classList.remove("show"), 2200);
    }

    function openApp() {
      document.getElementById("splashScreen").style.display = "none";
      document.getElementById("mainApp").style.display = "flex";
      renderAll();
    }

    function formatUptimeClock() {
      const sec = state.uptimeSec % 86400;
      const h = String(Math.floor(sec / 3600)).padStart(2, "0");
      const m = String(Math.floor((sec % 3600) / 60)).padStart(2, "0");
      const s = String(sec % 60).padStart(2, "0");
      return `${h}:${m}:${s}`;
    }

    setInterval(() => {
      state.uptimeSec += 1;
      const t = formatUptimeClock();
      const hc = document.getElementById("headerClock");
      const dc = document.getElementById("dialClockText");
      if (hc) hc.textContent = t;
      if (dc) dc.textContent = t;
    }, 1000);

    function goView(name) {
      document.querySelectorAll(".page-view").forEach(v => v.classList.remove("active"));
      const target = document.getElementById("view-" + name);
      if (target) target.classList.add("active");
      document.querySelectorAll(".nav-pill").forEach(p => p.classList.toggle("active", p.dataset.tab === name));
      renderAll();
    }

    function onVolChange(val) {
      state.vol = Number(val);
      document.getElementById("volReadout").textContent = state.vol + "%";

      // 4 parts -> 0..100%, 5th part -> 100..200%, 6th part -> 200..300% (max 500%)
      let litParts = 0;
      if (state.vol > 0) {
        if (state.vol <= 100) litParts = Math.ceil((state.vol / 100) * 4);
        else if (state.vol <= 200) litParts = 5;
        else litParts = 6;
      }

      for (let i = 0; i < 6; i++) {
        const el = document.getElementById("vp" + i);
        if (!el) continue;
        if (i < litParts) {
          el.style.background = i < 4 ? "#14b8a6" : i === 4 ? "#f97316" : "#ef4444";
        } else {
          el.style.background = "rgba(255, 255, 255, 0.14)";
        }
      }

      const warnEl = document.getElementById("volWarnText");
      warnEl.textContent = state.vol > 100
        ? "هشدار: حجم صدا بالاتر از 100% است — احتمال آسیب به بلندگوها وجود دارد"
        : "";
    }

    function curSong() {
      if (!state.songs.length) return { name: "song.mp3", folder: "/", size: "0 MB" };
      if (state.curSongIdx >= state.songs.length) state.curSongIdx = 0;
      return state.songs[state.curSongIdx];
    }

    function selectSong(idx) {
      state.curSongIdx = idx;
      state.playing = true;
      renderAll();
      toast("Selected: " + curSong().name);
    }

    function togglePlayState() {
      state.playing = !state.playing;
      renderAll();
      toast(state.playing ? "Playing: " + curSong().name : "Paused");
    }

    function nextSong() {
      if (!state.songs.length) return;
      state.curSongIdx = (state.curSongIdx + 1) % state.songs.length;
      renderAll();
    }

    function prevSong() {
      if (!state.songs.length) return;
      state.curSongIdx = (state.curSongIdx - 1 + state.songs.length) % state.songs.length;
      renderAll();
    }

    function openModal(html) {
      document.getElementById("modalCard").innerHTML = html;
      document.getElementById("modalBg").classList.add("open");
    }

    function closeModal() {
      document.getElementById("modalBg").classList.remove("open");
    }

    function stepKnob(key) {
      state[key] += 3;
      if (state[key] > 15) state[key] = -15;
      openEqDetailsModal();
    }

    function openEqDetailsModal() {
      openModal(`
        <strong>EQ &amp; Loop Controls</strong>
        <div class="grid-2">
          <div class="knob-box">
            <small>Bass (-15..+15)</small>
            <div class="knob-dial" onclick="stepKnob('bass')"><div class="knob-cap">${state.bass}</div></div>
          </div>
          <div class="knob-box">
            <small>Midrange (-15..+15)</small>
            <div class="knob-dial" onclick="stepKnob('mid')"><div class="knob-cap">${state.mid}</div></div>
          </div>
        </div>
        <div class="knob-box">
          <small>Treble (-15..+15)</small>
          <div class="knob-dial" onclick="stepKnob('treble')"><div class="knob-cap">${state.treble}</div></div>
        </div>
        <div class="btn-row">
          <button class="btn btn-teal" onclick="state.loopCount=(state.loopCount%5)+1;openEqDetailsModal()">Loop: ${state.loopCount}x</button>
          <button class="btn btn-gold" onclick="closeModal();toast('Saved')">OK</button>
        </div>
      `);
    }

    function openTrackDetailsModal(idx) {
      const s = state.songs[idx] || curSong();
      const folderOpts = state.folders.map(f => `<option value="${f}" ${s.folder === f ? "selected" : ""}>${f}</option>`).join("");
      openModal(`
        <strong>Song Details</strong>
        <div>Name: <strong>${s.name}</strong></div>
        <div>Size: ${s.size}</div>
        <div>Folder: ${s.folder}</div>
        <label>Move to folder:</label>
        <select id="moveSongFolderSel">${folderOpts}</select>
        <div class="btn-row">
          <button class="btn btn-teal" onclick="moveSongConfirm(${idx})">Move</button>
          <button class="btn btn-pink" onclick="deleteSongConfirm(${idx})">Delete</button>
          <button class="btn btn-ghost" onclick="closeModal()">Close</button>
        </div>
      `);
    }

    function moveSongConfirm(idx) {
      const targetFolder = document.getElementById("moveSongFolderSel").value;
      state.songs[idx].folder = targetFolder;
      closeModal();
      renderAll();
      toast("Moved to " + targetFolder);
    }

    function deleteSongConfirm(idx) {
      state.songs.splice(idx, 1);
      closeModal();
      renderAll();
      toast("Deleted");
    }

    function openSdAddChoice() {
      openModal(`
        <strong>Add to micro SD</strong>
        <button class="btn btn-gold" onclick="openAddSongForm()">Add song</button>
        <button class="btn btn-teal" onclick="openAddFolderForm()">Add folder</button>
        <button class="btn btn-ghost" onclick="closeModal()">Cancel</button>
      `);
    }

    function openAddSongForm() {
      const opts = state.folders.map(f => `<option value="${f}">${f}</option>`).join("");
      openModal(`
        <strong>Add song</strong>
        <input type="text" id="newSongNameInp" placeholder="e.g. track_05.mp3" />
        <select id="newSongFolderInp">${opts}</select>
        <div class="btn-row">
          <button class="btn btn-gold" onclick="confirmAddSong()">Save</button>
          <button class="btn btn-ghost" onclick="closeModal()">Cancel</button>
        </div>
      `);
    }

    function confirmAddSong() {
      const name = (document.getElementById("newSongNameInp").value || "").trim() || ("song_" + (state.songs.length + 1) + ".mp3");
      const folder = document.getElementById("newSongFolderInp").value;
      state.songs.push({ name, folder, size: "3.9 MB" });
      closeModal();
      renderAll();
      toast("Song added");
    }

    function openAddFolderForm() {
      openModal(`
        <strong>Add folder</strong>
        <input type="text" id="newFolderNameInp" placeholder="e.g. /Morning" />
        <div class="btn-row">
          <button class="btn btn-teal" onclick="confirmAddFolder()">Create</button>
          <button class="btn btn-ghost" onclick="closeModal()">Cancel</button>
        </div>
      `);
    }

    function confirmAddFolder() {
      let f = (document.getElementById("newFolderNameInp").value || "").trim();
      if (!f) return;
      if (!f.startsWith("/")) f = "/" + f;
      if (!state.folders.includes(f)) state.folders.push(f);
      closeModal();
      renderAll();
      toast("Folder created");
    }

    function openFolderMenu(fIdx) {
      const fName = state.folders[fIdx];
      if (fName === "/") {
        toast("Root folder");
        return;
      }
      openModal(`
        <strong>Folder: ${fName}</strong>
        <div class="btn-row">
          <button class="btn btn-pink" onclick="deleteFolderMoveUp(${fIdx})">Delete (move files up)</button>
          <button class="btn btn-ghost" onclick="closeModal()">Close</button>
        </div>
      `);
    }

    function deleteFolderMoveUp(fIdx) {
      const fName = state.folders[fIdx];
      state.songs.forEach(s => {
        if (s.folder === fName) s.folder = "/";
      });
      state.folders.splice(fIdx, 1);
      if (state.currentFolder === fName) state.currentFolder = "/";
      closeModal();
      renderAll();
      toast("Folder removed; files moved up");
    }

    function openCreatePlaylistModal() {
      openModal(`
        <strong>New playlist</strong>
        <input type="text" id="newPlTitleInp" placeholder="Playlist name" />
        <div class="btn-row">
          <button class="btn btn-gold" onclick="confirmCreatePlaylist()">OK</button>
          <button class="btn btn-ghost" onclick="closeModal()">Cancel</button>
        </div>
      `);
    }

    function confirmCreatePlaylist() {
      const name = (document.getElementById("newPlTitleInp").value || "").trim();
      if (!name) return;
      if (!state.playlists[name]) state.playlists[name] = [];
      state.activePlaylist = name;
      closeModal();
      renderAll();
      toast("Created: " + name);
    }

    function renameActivePlaylist() {
      openModal(`
        <strong>Rename playlist</strong>
        <input type="text" id="renamePlInp" value="${state.activePlaylist}" />
        <div class="btn-row">
          <button class="btn btn-gold" onclick="confirmRenamePlaylist()">Save</button>
          <button class="btn btn-ghost" onclick="closeModal()">Cancel</button>
        </div>
      `);
    }

    function confirmRenamePlaylist() {
      const nextName = (document.getElementById("renamePlInp").value || "").trim();
      const oldName = state.activePlaylist;
      if (nextName && nextName !== oldName) {
        state.playlists[nextName] = state.playlists[oldName] || [];
        delete state.playlists[oldName];
        state.activePlaylist = nextName;
        renderAll();
        toast("Renamed");
      }
      closeModal();
    }

    function onPlaylistSelect() {
      state.activePlaylist = document.getElementById("plSelectBox").value;
      renderAll();
    }

    function toggleSongInPlaylist(songName, checked) {
      const list = state.playlists[state.activePlaylist] || [];
      if (checked && !list.includes(songName)) list.push(songName);
      if (!checked) state.playlists[state.activePlaylist] = list.filter(x => x !== songName);
      renderAll();
    }

    function openProgramEditor(editIdx) {
      const existing = editIdx !== null ? state.programs[editIdx] : {
        name: "Program " + (state.programs.length + 1),
        time: "08:00",
        days: ["Sat"],
        vol: 100,
        relays: [],
        relayOff: false,
        enabled: true
      };

      const allDays = ["Sat", "Sun", "Mon", "Tue", "Wed", "Thu", "Fri"];
      const dayChips = allDays.map(d => {
        const sel = existing.days.includes(d) ? "selected" : "";
        return `<button type="button" class="chip-btn ${sel}" data-day="${d}" onclick="this.classList.toggle('selected')">${d}</button>`;
      }).join("");

      const relayChips = [1, 2, 3, 4, 5, 6, 7, 8].map(r => {
        const sel = existing.relays.includes(r) ? "selected" : "";
        return `<button type="button" class="chip-btn ${sel}" data-relay="${r}" onclick="onRelayToggle(this)">R${r}</button>`;
      }).join("");

      openModal(`
        <strong>Program / Alarm</strong>
        <input type="text" id="progTitleFld" value="${existing.name}" placeholder="Program name" />
        <div class="grid-2">
          <input type="text" id="progTimeFld" value="${existing.time}" placeholder="HH:MM" />
          <input type="number" id="progVolFld" min="0" max="500" value="${existing.vol}" placeholder="Volume %" />
        </div>
        <small style="color:var(--text-sub);">Days:</small>
        <div class="chip-grid" id="progDaysGrid">${dayChips}</div>
        <small style="color:var(--text-sub);">Relays 1..8 or Off:</small>
        <div class="chip-grid" id="progRelaysGrid">
          ${relayChips}
          <button type="button" class="chip-btn ${existing.relayOff ? "selected" : ""}" id="relayOffChip" onclick="onRelayOffToggle(this)">Off</button>
        </div>
        <div class="btn-row">
          <button class="btn btn-pink" onclick="saveProgramItem(${editIdx})">Save</button>
          <button class="btn btn-ghost" onclick="closeModal()">Cancel</button>
        </div>
      `);
    }

    function onRelayToggle(btn) {
      btn.classList.toggle("selected");
      const anyOn = Array.from(document.querySelectorAll("#progRelaysGrid [data-relay]")).some(b => b.classList.contains("selected"));
      if (anyOn) document.getElementById("relayOffChip").classList.remove("selected");
    }

    function onRelayOffToggle(btn) {
      btn.classList.toggle("selected");
      if (btn.classList.contains("selected")) {
        document.querySelectorAll("#progRelaysGrid [data-relay]").forEach(b => b.classList.remove("selected"));
      }
    }

    function saveProgramItem(editIdx) {
      const name = (document.getElementById("progTitleFld").value || "").trim() || "Program";
      const time = (document.getElementById("progTimeFld").value || "08:00").trim();
      const vol = Number(document.getElementById("progVolFld").value || 100);
      const days = Array.from(document.querySelectorAll("#progDaysGrid .chip-btn.selected")).map(b => b.dataset.day);
      const relays = Array.from(document.querySelectorAll("#progRelaysGrid [data-relay].selected")).map(b => Number(b.dataset.relay));
      const relayOff = document.getElementById("relayOffChip").classList.contains("selected");

      const obj = { name, time, days, vol, relays, relayOff, enabled: true };
      if (editIdx !== null) state.programs[editIdx] = obj;
      else state.programs.push(obj);

      closeModal();
      renderAll();
      toast("Program saved");
    }

    function openProgramMenu(idx) {
      openModal(`
        <strong>${state.programs[idx].name}</strong>
        <div class="btn-row">
          <button class="btn btn-teal" onclick="closeModal();openProgramEditor(${idx})">Edit</button>
          <button class="btn btn-gold" onclick="state.programs[${idx}].enabled=!state.programs[${idx}].enabled;closeModal();renderAll()">On / Off</button>
          <button class="btn btn-pink" onclick="state.programs.splice(${idx},1);closeModal();renderAll()">Delete</button>
        </div>
      `);
    }

    function addDeviceToList(target) {
      const name = (document.getElementById("devNameInput").value || "").trim() || "Device";
      const model = (document.getElementById("devModelInput").value || "").trim() || "Generic";
      const item = { name, model };
      if (target === "white") state.whitelist.push(item);
      else state.blacklist.push(item);
      document.getElementById("devNameInput").value = "";
      document.getElementById("devModelInput").value = "";
      renderAll();
      toast("Added to " + (target === "white" ? "Whitelist" : "Blacklist"));
    }

    function openDeviceMenu(listName, idx) {
      const other = listName === "white" ? "black" : "white";
      openModal(`
        <strong>Device options</strong>
        <div class="btn-row">
          <button class="btn btn-teal" onclick="moveDevice(${listName === 'white' ? 0 : 1},${idx})">Move to ${other === "white" ? "Whitelist" : "Blacklist"}</button>
          <button class="btn btn-pink" onclick="removeDevice(${listName === 'white' ? 0 : 1},${idx})">Remove</button>
        </div>
      `);
    }

    function moveDevice(fromWhite, idx) {
      const src = fromWhite ? state.whitelist : state.blacklist;
      const dst = fromWhite ? state.blacklist : state.whitelist;
      const [item] = src.splice(idx, 1);
      if (item) dst.push(item);
      closeModal();
      renderAll();
    }

    function removeDevice(fromWhite, idx) {
      const src = fromWhite ? state.whitelist : state.blacklist;
      src.splice(idx, 1);
      closeModal();
      renderAll();
    }

    function syncTimeFromPhone() {
      const now = new Date();
      state.uptimeSec = now.getHours() * 3600 + now.getMinutes() * 60 + now.getSeconds();
      document.getElementById("cfgManualTime").value = formatUptimeClock();
      toast("Synced with phone clock");
    }

    function applySettings() {
      state.dateStr = (document.getElementById("cfgManualDate").value || state.dateStr).trim();
      const tStr = (document.getElementById("cfgManualTime").value || "").trim();
      const parts = tStr.split(":");
      if (parts.length === 3) {
        state.uptimeSec = (Number(parts[0]) % 24) * 3600 + (Number(parts[1]) % 60) * 60 + (Number(parts[2]) % 60);
      }
      renderAll();
      toast("Settings saved");
    }

    function renderConnection() {
      const wBox = document.getElementById("whitelistCards");
      const bBox = document.getElementById("blacklistCards");
      const wOn = document.getElementById("wlEnabledChk").checked;
      const bOn = document.getElementById("blEnabledChk").checked;

      wBox.innerHTML = state.whitelist.map((d, i) => `
        <div class="row-card" style="opacity:${wOn ? 1 : 0.5};">
          <div><strong>${d.name}</strong><br><small style="color:var(--text-sub);">${d.model}</small></div>
          <button class="btn btn-ghost" onclick="openDeviceMenu('white',${i})">&#8942;</button>
        </div>
      `).join("") || `<small style="color:var(--text-sub);">Empty</small>`;

      bBox.innerHTML = state.blacklist.map((d, i) => `
        <div class="row-card" style="opacity:${bOn ? 1 : 0.5};">
          <div><strong>${d.name}</strong><br><small style="color:var(--text-sub);">${d.model}</small></div>
          <button class="btn btn-ghost" onclick="openDeviceMenu('black',${i})">&#8942;</button>
        </div>
      `).join("") || `<small style="color:var(--text-sub);">Empty</small>`;
    }

    function renderAll() {
      const cur = curSong();
      document.getElementById("dialDateText").textContent = state.dateStr;
      document.getElementById("homeDateStrip").textContent = state.dateStr;
      document.getElementById("homeCountsStrip").textContent = `${state.songs.length} songs &bull; ${state.programs.length} programs`;
      document.getElementById("songBannerName").textContent = cur.name;
      document.getElementById("songCoverLabel").textContent = cur.name;
      document.getElementById("songCoverDisc").classList.toggle("spin", state.playing);
      document.getElementById("playIconBtn").innerHTML = state.playing ? "&#10074;&#10074;" : "&#9654;";

      document.getElementById("songListCards").innerHTML = state.songs.map((s, i) => `
        <div class="row-card">
          <div onclick="selectSong(${i})" style="cursor:pointer;flex:1;"><strong>${s.name}</strong></div>
          <button class="btn btn-ghost" onclick="openTrackDetailsModal(${i})">&#8942;</button>
        </div>
      `).join("");

      document.getElementById("sdCurrentFolderLabel").textContent = "Folder: " + state.currentFolder;
      document.getElementById("sdFoldersList").innerHTML = state.folders.map((f, i) => `
        <div class="row-card">
          <div onclick="state.currentFolder='${f}';renderAll()" style="cursor:pointer;flex:1;">&#128193; ${f}</div>
          <button class="btn btn-ghost" onclick="openFolderMenu(${i})">&#8942;</button>
        </div>
      `).join("");

      const visibleFiles = state.songs.filter(s => state.currentFolder === "/" ? true : s.folder === state.currentFolder);
      document.getElementById("sdFilesList").innerHTML = visibleFiles.map(s => {
        const realIdx = state.songs.indexOf(s);
        return `
          <div class="row-card">
            <div onclick="selectSong(${realIdx});goView('song')" style="cursor:pointer;flex:1;">
              <strong>${s.name}</strong><br><small style="color:var(--text-sub);">${s.folder}</small>
            </div>
            <button class="btn btn-ghost" onclick="openTrackDetailsModal(${realIdx})">&#8942;</button>
          </div>
        `;
      }).join("");

      document.getElementById("programsCards").innerHTML = state.programs.map((p, i) => {
        const rTxt = p.relayOff ? "Off" : (p.relays.length ? p.relays.map(r => "R" + r).join(",") : "None");
        return `
          <div class="row-card">
            <div>
              <strong>${p.name}</strong> (${p.time}) ${p.enabled ? "[ON]" : "[OFF]"}<br>
              <small style="color:var(--text-sub);">Days: ${p.days.join(",")} | Vol: ${p.vol}% | Relays: ${rTxt}</small>
            </div>
            <button class="btn btn-ghost" onclick="openProgramMenu(${i})">&#8942;</button>
          </div>
        `;
      }).join("");

      const plSel = document.getElementById("plSelectBox");
      plSel.innerHTML = Object.keys(state.playlists).map(k => `<option value="${k}" ${k === state.activePlaylist ? "selected" : ""}>${k}</option>`).join("");
      document.getElementById("plActiveTitle").textContent = state.activePlaylist;

      const curPlList = state.playlists[state.activePlaylist] || [];
      document.getElementById("plCheckboxList").innerHTML = state.songs.map(s => {
        const chk = curPlList.includes(s.name) ? "checked" : "";
        return `
          <label class="row-card" style="cursor:pointer;">
            <span>${s.name}</span>
            <input type="checkbox" ${chk} onchange="toggleSongInPlaylist('${s.name.replace(/'/g, "\\'")}',this.checked)" />
          </label>
        `;
      }).join("");

      document.getElementById("connectedDevicesList").innerHTML = state.connectedDevices.map(d => `
        <div class="row-card">
          <div><strong>${d.name}</strong><br><small style="color:var(--text-sub);">${d.model}</small></div>
          <button class="btn btn-pink" onclick="state.blacklist.push({name:'${d.name}',model:'${d.model}'});renderAll();toast('Blocked')">Block</button>
        </div>
      `).join("");

      renderConnection();
      onVolChange(state.vol);
    }

    renderAll();
  </script>
</body>
</html>
)rawliteral";

void handleRoot() {
  server.send_P(200, "text/html; charset=utf-8", INDEX_HTML);
}

void handleStatus() {
  String json = "{\"brand\":\"AUREN\",\"ssid\":\"";
  json += AP_SSID;
  json += "\",\"ip\":\"";
  json += WiFi.softAPIP().toString();
  json += "\"}";
  server.send(200, "application/json; charset=utf-8", json);
}

void handleNotFound() {
  server.send(404, "text/plain; charset=utf-8", "Not Found");
}

void setup() {
  Serial.begin(115200);
  delay(150);

  WiFi.mode(WIFI_AP);
  WiFi.softAP(AP_SSID, AP_PASS);

  server.on("/", HTTP_GET, handleRoot);
  server.on("/api/status", HTTP_GET, handleStatus);
  server.onNotFound(handleNotFound);
  server.begin();
}

void loop() {
  server.handleClient();
}