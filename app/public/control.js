/* PC window: live picture, remote buttons for the phone, the webcam and every setting. */
(function () {
  'use strict';
  const $ = function (id) { return document.getElementById(id); };
  const all = function (q) { return Array.prototype.slice.call(document.querySelectorAll(q)); };
  const video = $('video'), box = $('view');

  let settings = { mirror: false, rotate: 0, fill: true, sharpen: false, bright: 0, contrast: 0, colour: 0, warm: 0 };
  let prefs = { theme: 'Auto', onTop: false, awake: true, sounds: true, hideBlack: false, grid: false, recOn: 'phone', recSound: true, photo: 'jpg', timer: 0, months: false };
  let webcam = null, testing = false, hidden = false;
  let cam = null;            // latest state reported by the phone
  let live = false, folder = '';
  let mode = 'photo', filter = 'all', tab = 'General';
  let laptopRec = null, recStartedAt = 0, counting = null;

  /* ------------------------------------------------------------ helpers */

  function toast(text, bad) {
    const el = document.createElement('div');
    el.className = 'toast' + (bad ? ' bad' : '');
    el.textContent = text;
    $('toasts').appendChild(el);
    setTimeout(function () { el.remove(); }, bad ? 6000 : 2600);
  }
  function el(tag, cls, text) { const e = document.createElement(tag); if (cls) e.className = cls; if (text != null) e.textContent = text; if (tag === 'button') e.type = 'button'; return e; }
  function copy(text, what) {
    navigator.clipboard.writeText(text).then(function () { toast(what + ' copied'); }, function () { toast('Windows did not allow copying.', true); });
  }
  function post(url, body) {
    return fetch(url, { method: 'POST', body: body == null ? '' : typeof body === 'string' ? body : JSON.stringify(body) }).then(function (r) { return r.json(); });
  }
  function oops() { toast('That did not work. Please try again.', true); }
  function open(what) { post('/api/open?' + what).catch(oops); }
  function size(bytes) {
    if (bytes > 1048576) return (bytes / 1048576).toFixed(bytes > 10485760 ? 0 : 1) + ' MB';
    return Math.max(1, Math.round(bytes / 1024)) + ' KB';
  }
  function clock(ms) {
    const s = Math.max(0, Math.floor(ms / 1000)), p = function (n) { return String(n).padStart(2, '0'); };
    return (s >= 3600 ? p(Math.floor(s / 3600)) + ':' : '') + p(Math.floor(s / 60) % 60) + ':' + p(s % 60);
  }
  function when(t) {
    const d = new Date(t), today = new Date(); today.setHours(0, 0, 0, 0);
    const days = Math.floor((today - new Date(d).setHours(0, 0, 0, 0)) / 86400000 + 0.5), time = d.toLocaleTimeString([], { hour: '2-digit', minute: '2-digit' });
    return (days <= 0 ? 'Today' : days === 1 ? 'Yesterday' : d.toLocaleDateString([], { day: 'numeric', month: 'long' })) + ', ' + time;
  }
  // Ask first, for things that cannot be taken back at once.
  function ask(title, text, yes, then) {
    $('askTitle').textContent = title; $('askText').textContent = text; $('askYes').textContent = yes;
    $('askYes').onclick = function () { $('ask').close(); then(); };
    $('ask').showModal();
  }
  $('askNo').onclick = function () { $('ask').close(); };

  let audio = null;
  function sound(kind) {
    if (!prefs.sounds) return;
    try {
      audio = audio || new AudioContext();
      const t = audio.currentTime, g = audio.createGain(); g.connect(audio.destination);
      if (kind === 'click') { // a short burst of noise, like a shutter
        const b = audio.createBuffer(1, 2400, 48000), d = b.getChannelData(0);
        for (let i = 0; i < d.length; i++) d[i] = (Math.random() * 2 - 1) * Math.exp(-i / 260) * (i > 1100 && i < 1300 ? 2 : 1);
        const s = audio.createBufferSource(); s.buffer = b; g.gain.value = 0.25; s.connect(g); s.start(t);
      } else {
        const notes = kind === 'on' ? [523, 784] : kind === 'tick' ? [660] : [523, 392];
        notes.forEach(function (f, i) { const o = audio.createOscillator(); o.frequency.value = f; o.connect(g); o.start(t + i * 0.11); o.stop(t + i * 0.11 + 0.1); });
        g.gain.setValueAtTime(0.09, t); g.gain.exponentialRampToValueAtTime(0.001, t + notes.length * 0.11 + 0.06);
      }
    } catch (_) {}
  }

  /* --------------------------------------------------------------- pages */

  function go(page) {
    document.body.dataset.page = page;
    all('nav [data-go]').forEach(function (b) { b.classList.toggle('on', b.dataset.go === page); if (b.dataset.go === page) b.setAttribute('aria-current', 'page'); else b.removeAttribute('aria-current'); });
    if (page === 'Live') fit();
    if (page === 'Settings') drawSettings();
    if (page === 'Saved') loadSaved();
  }
  all('[data-go]').forEach(function (b) { b.onclick = function () { go(b.dataset.go); }; });
  all('[data-link]').forEach(function (b) { b.onclick = function () { open('link=' + b.dataset.link); }; });

  const night = matchMedia('(prefers-color-scheme: dark)');
  function isDark() { return prefs.theme === 'Dark' || prefs.theme === 'Auto' && night.matches; }
  function paint() {
    if (prefs.theme === 'Auto') delete document.documentElement.dataset.theme; else document.documentElement.dataset.theme = prefs.theme;
    try { localStorage.setItem('camvoy-theme', prefs.theme); } catch (_) {}
    $('themeName').textContent = prefs.theme;
  }
  function savePrefs(patch) {
    prefs = Object.assign({}, prefs, patch);
    paint(); render();
    return post('/api/prefs?dark=' + (isDark() ? 1 : 0), patch).catch(oops);
  }
  night.addEventListener('change', function () { savePrefs({}); });
  $('themeBtn').onclick = function () { savePrefs({ theme: { Auto: 'Light', Light: 'Dark', Dark: 'Auto' }[prefs.theme] }); if (document.body.dataset.page === 'Settings') drawSettings(); };

  /* ------------------------------------------------------------- picture */

  function fit() { CB.layout(video, box, settings); look(); }
  new ResizeObserver(fit).observe(box);
  // The same sliders on the preview as in the call.
  function look() {
    const s = settings, on = s.bright || s.contrast || s.colour || s.warm;
    box.style.filter = on ? 'url(#look)' : '';
    if (!on) return;
    all('#look feFuncR, #look feFuncG, #look feFuncB').forEach(function (f) { f.setAttribute('exponent', Math.pow(2, -s.bright / 50)); });
    const c = Math.pow(2, s.contrast / 50), t = 1 + s.colour / 50, w = s.warm / 50, K = [0.2126, 0.7152, 0.0722], add = [0.105, -0.019, -0.124], m = [];
    for (let r = 0; r < 3; r++) {
      for (let k = 0; k < 3; k++) m.push(c * ((r === k ? t : 0) + (1 - t) * K[k]));
      m.push(0, 0.5 - 0.5 * c + w * add[r]);
    }
    $('lookM').setAttribute('values', m.concat([0, 0, 0, 1, 0]).map(function (x) { return x.toFixed(4); }).join(' '));
  }
  let saveTimer = null;
  function saveSettings(patch) {
    settings = Object.assign({}, settings, patch);
    fit(); render();
    worker.postMessage({ view: settings });
    clearTimeout(saveTimer);
    saveTimer = setTimeout(function () { post('/api/settings', settings).catch(function () {}); }, 120);
  }

  /* ------------------------------------------------------------- viewer */

  const viewer = CB.viewer({
    video: video,
    onHello: function (m) {
      if (m.prefs) { prefs = Object.assign(prefs, m.prefs); video.muted = true; savePrefs({}); }
      if (m.folder) folder = m.folder;
      cover(m);
    },
    onStatus: function (s) {
      const was = live;
      live = s === 'live';
      document.body.classList.toggle('live', live);
      $('status').className = 'chip ' + s;
      $('statusText').textContent = s === 'live' ? 'Live from your phone' : s === 'connecting' ? 'Connecting to phone' : 'Waiting for phone';
      $('emptyTitle').textContent = s === 'connecting' ? 'Connecting…' : 'No phone connected';
      $('emptyText').textContent = s === 'connecting' ? 'The picture shows up in a moment.' : 'Scan the code once and your phone becomes the camera.';
      $('emptyBtn').hidden = s === 'connecting';
      if (live && !was) { sound('on'); tellPhone(); if (document.body.dataset.page === 'Phone') go('Live'); }
      if (!live) { if (was) sound('off'); $('stats').hidden = $('verdict').hidden = true; stopLaptopRec(); stopCount(); ['qPhone', 'qPc', 'qCall'].forEach(function (i) { $(i).textContent = '–'; }); }
      if (s === 'waiting') cam = null;
      render(); refreshSettings();
    },
    onState: function (state) { cam = state; render(); refreshSettings(); },
    onSettings: function (s) { settings = Object.assign({}, settings, s); worker.postMessage({ view: settings }); fit(); render(); },
    onCapture: function (c) { if (c.kind === 'photo') sound('click'); toast(c.kind === 'photo' ? 'Photo saved' : 'Video saved (' + size(c.size) + ')'); loadSaved(); },
    onNotice: function (n) { toast(n.text, true); },
    onTrack: pump,
    onCamera: function (c) { webcam = c; renderWebcam(); },
    onCover: cover,
    onAsk: function (m) { // a button pressed on the phone
      if (m.what === 'hide') hideMe(!!m.on);
      else if (m.what === 'state') tellPhone();
    },
  });

  function cover(m) {
    testing = !!m.test; hidden = !!m.hide;
    $('hiddenCard').hidden = !hidden;
    $('hiddenText').textContent = prefs.hideBlack ? 'Your call sees a black picture.' : 'Your call sees a "Camera paused" card.';
    tellPhone(); renderWebcam(); render(); refreshSettings();
  }
  function tellPhone() { if (live) viewer.command('pc', { hide: hidden, photo: prefs.photo, sound: prefs.recSound }); }
  function hideMe(on) { post('/api/hide?on=' + (on ? 1 : 0)).catch(oops); }

  /* -------------------------------------------------------------- webcam */

  // Pictures go from the live video to the webcam in a background worker,
  // and only while a call app is using it.
  const worker = new Worker('pump.js');
  let pumped = 0, pumpInfo = {}, pumpTrack = null, stalled = 0;
  worker.onmessage = function (e) {
    if (e.data.fps != null) { pumped = e.data.fps; pumpInfo = e.data; }
    if (e.data.error) post('/api/log', { pump: e.data.error });
  };
  function pump(track) {
    pumpTrack = track;
    try {
      const readable = new MediaStreamTrackProcessor({ track: track, maxBufferSize: 1 }).readable;
      worker.postMessage({ readable: readable }, [readable]);
    } catch (err) { post('/api/log', { pump: String(err) }); }
  }
  function biggest(uses) {
    return uses.map(function (u) { return u.split('x').map(Number); }).sort(function (a, b) { return b[0] - a[0]; })[0];
  }
  function renderWebcam() {
    const c = webcam;
    if (!c) return;
    const inUse = c.uses.length > 0;
    worker.postMessage({ active: inUse && !testing && !hidden, size: inUse ? biggest(c.uses) : null });
    const tag = $('camTag');
    tag.className = 'tag' + (inUse && !testing && !hidden ? ' good' : inUse ? ' warn' : '');
    tag.textContent = !c.supported ? 'Not on this Windows' : inUse ? (hidden ? 'Hidden' : testing ? 'Test picture' : 'In a call') : c.running ? 'Ready' : 'Off';
    $('camText').textContent = !c.supported ? 'The webcam part needs Windows 10 or 11. Photos and videos work without it.'
      : inUse ? 'Your call gets a ' + biggest(c.uses)[1] + 'p picture.'
      : c.running ? 'In Meet, Zoom or Teams, choose "Camvoy Camera" in the video settings.'
      : c.error || 'One-time setup. Windows asks for permission once, then call apps can use your phone.';
    $('camOn').hidden = !c.supported || c.running;
    $('camOn').textContent = c.installed ? 'Try again' : 'Turn on webcam';
    $('camPrivacy').hidden = !(c.supported && c.installed && !c.running);
    $('hide').hidden = $('camTools').hidden = !c.running;
    $('hide').textContent = hidden ? 'Show me again' : 'Hide me';
    $('hide').setAttribute('aria-pressed', hidden);
    $('camShot').disabled = !inUse || testing || hidden;
    $('camTest').textContent = testing ? 'Stop test' : 'Test picture';
    $('camTest').classList.toggle('on', testing);
    refreshSettings();
  }
  let camBusy = false;
  function setCamera(what) {
    if (camBusy) return;
    camBusy = true; $('camOn').disabled = true;
    post('/api/camera/' + what).then(function (r) {
      webcam = r.camera; renderWebcam();
      if (r.error) toast(r.error, true);
      else toast(what === 'install' ? 'Webcam is ready' : 'Webcam removed from Windows');
    }).catch(oops).then(function () { camBusy = false; $('camOn').disabled = false; });
  }
  function testPicture(on) { post('/api/test-picture?on=' + (on ? 1 : 0)).catch(oops); }
  function checkCall() {
    post('/api/webcam-picture').then(function (r) { if (r.error) toast(r.error, true); else { toast('Saved the picture your call gets'); loadSaved(); } }).catch(oops);
  }
  $('camOn').onclick = function () { setCamera('install'); };
  $('camTest').onclick = function () { testPicture(!testing); };
  $('camShot').onclick = checkCall;
  $('camPrivacy').onclick = function () { open('link=camera'); };
  $('hide').onclick = function () { hideMe(!hidden); };

  /* -------------------------------------------------------------- render */

  function recording() { return !!laptopRec || !!(cam && cam.recording); }
  function press(id, on) { $(id).setAttribute('aria-pressed', !!on); }

  function render() {
    const rec = recording();
    document.body.classList.toggle('recording', rec);
    document.body.classList.toggle('video', mode === 'video' || rec);
    $('shutter').setAttribute('aria-label', rec ? 'Stop recording' : mode === 'video' ? 'Record video' : 'Take photo');
    if (rec && !recStartedAt) recStartedAt = Date.now() - ((cam && cam.recording && cam.recElapsed) || 0);
    if (!rec) recStartedAt = 0;
    $('recBadge').hidden = !rec;
    all('#mode button').forEach(function (b) { b.classList.toggle('on', (b.dataset.v === 'video') === (mode === 'video' || rec)); b.disabled = rec; });
    press('mirror', settings.mirror); press('fill', settings.fill); press('sharpen', settings.sharpen); press('listen', !video.muted);
    $('grid').hidden = !prefs.grid; $('gridBtn').classList.toggle('on', prefs.grid);
    $('timerBtn').textContent = 'Timer: ' + (prefs.timer ? prefs.timer + ' s' : 'off');
    const no = !live || !cam;
    all('.needs-live button, .needs-live select, .needs-live input').forEach(function (b) { if (!b.closest('#mode')) b.disabled = no; });
    $('timerBtn').disabled = false;
    $('listen').disabled = no || !cam.mic;
    $('stats').hidden = no;
    $('phoneTag').textContent = live ? 'Live now' : 'Not connected'; $('phoneTag').className = 'tag' + (live ? ' good' : '');
    $('phoneName').textContent = cam && cam.device || 'Phone';
    $('phoneText').textContent = cam ? (cam.facing === 'user' ? 'Front camera' : 'Back camera') + (cam.mic ? ', microphone on' : ', no microphone') : 'Scan the code to connect.';
    if (no) {
      $('zoomField').classList.remove('none');
      if (!$('lens').options.length) $('lens').add(new Option('Standard', ''));
      return;
    }

    $('flip').disabled = $('refocus').disabled = $('lens').disabled = $('quality').disabled = $('fps').disabled = rec;
    if (document.activeElement !== $('quality')) $('quality').value = cam.quality;
    if (document.activeElement !== $('fps')) $('fps').value = String(cam.fps);
    const z = cam.caps && cam.caps.zoom;
    $('zoomField').classList.toggle('none', !z);
    if (z) {
      if (document.activeElement !== $('zoom') || !zoomTimer) { $('zoom').min = z.min; $('zoom').max = Math.min(z.max, Math.max(5, z.min * 5)); $('zoom').step = z.step || 0.1; $('zoom').value = cam.zoom || z.min; }
      $('zoomText').textContent = (Math.round(($('zoom').value) * 10) / 10) + '×';
      const key = $('zoom').min + '-' + $('zoom').max, marks = $('zoomMarks');
      if (marks.dataset.key !== key) {
        marks.dataset.key = key; marks.textContent = '';
        for (let i = 0; i < 5; i++) marks.appendChild(el('span', '', Math.round((+$('zoom').min + ($('zoom').max - $('zoom').min) * i / 4) * 10) / 10 + '×'));
      }
    }
    const lenses = cam.lenses || [], key = JSON.stringify(lenses);
    if ($('lens').dataset.key !== key) {
      $('lens').dataset.key = key; $('lens').textContent = '';
      if (!lenses.length) $('lens').add(new Option('Standard', ''));
      lenses.forEach(function (l) { $('lens').add(new Option(l.name.replace(/ Camera$/, ''), l.id)); });
    }
    if (document.activeElement !== $('lens')) $('lens').value = cam.lens || '';
    $('torch').disabled = !(cam.caps && cam.caps.torch);
    $('torch').title = $('torch').disabled ? 'This camera has no light the browser can use' : '';
    $('torch').classList.toggle('on', !!cam.torch);
    $('micBtn').disabled = !cam.mic && !cam.micOff;
    $('micBtn').textContent = cam.mic ? 'Phone mic on' : cam.micOff ? 'Phone mic off' : 'No phone mic';
  }

  setInterval(function () { if (recStartedAt) $('recTime').textContent = clock(Date.now() - recStartedAt); }, 250);

  let ticks = 0;
  setInterval(async function () {
    if (!live) return;
    try {
      const s = await viewer.stats();
      if (!s || !s.width) return;
      const out = (cam && cam.sending) || {}, use = webcam && webcam.uses.length ? biggest(webcam.uses) : null;
      const upright = cam && cam.height > cam.width && settings.rotate !== 90 && settings.rotate !== 270;
      $('qPhone').textContent = out.width ? out.width + '×' + out.height + ', ' + out.fps + ' fps' : '…';
      $('qPc').textContent = s.width + '×' + s.height + ', ' + s.fps + ' fps';
      $('qCall').textContent = use ? use.join('×') + ', ' + pumped + ' fps' : 'not in use';
      $('stats').textContent = Math.min(s.width, s.height) + 'p · ' + s.fps + ' fps' + (s.rtt != null ? ' · ' + s.rtt + ' ms' : '');
      const v = testing ? 'The test picture is on, so your call sees colour bars.'
        : hidden ? ''
        : upright ? 'Turn the phone sideways to fill the whole call picture.'
        : cam && cam.softBackground ? 'The iPhone\'s Portrait effect blurs the background. Turn it off in Control Center.'
        : out.limit === 'cpu' ? 'The phone is working hard or getting hot. Set Quality to 720p.'
        : out.limit === 'bandwidth' ? 'WiFi is limiting the picture. Move closer to the router or use 5 GHz WiFi.'
        : out.width && Math.min(out.width, out.height) < 700 ? 'The phone is sending a small picture. Set Quality to 1080p.'
        : use && use[1] < 720 ? 'Your call app takes a small picture. In Meet: Settings, Video, Send resolution.'
        : use && pumped < 15 && s.fps > 20 ? 'This PC is busy, so the call may look jerky. Close heavy programs or use 720p.'
        : '';
      $('verdict').hidden = !v; $('verdict').textContent = v;
      // The call is waiting and pictures are arriving, yet none reach it: start the hand-off again.
      if (use && !testing && !hidden && s.fps > 5 && pumped === 0) {
        if (++stalled >= 3 && pumpTrack && pumpTrack.readyState === 'live') {
          stalled = 0;
          post('/api/log', { pump: 'stalled, restarting', info: pumpInfo });
          pump(pumpTrack); renderWebcam();
        }
      } else stalled = 0;
      if (++ticks % 10 === 0) {
        post('/api/log', { phone: out, camera: cam && cam.width + 'x' + cam.height, quality: cam && cam.quality, pc: s, call: use ? use.join('x') : '', pumped: pumped, test: testing, hide: hidden, soft: !!(cam && cam.softBackground), pump: pumpInfo, view: settings });
      }
    } catch (_) {}
  }, 1000);

  /* ----------------------------------------------------- recording (PC) */

  function startLaptopRec() {
    const src = viewer.stream();
    if (!src || !src.getVideoTracks().length) return toast('No picture to record yet.', true);
    const tracks = src.getVideoTracks().slice(0, 1);
    if (prefs.recSound) src.getAudioTracks().slice(0, 1).forEach(function (t) { tracks.push(t); });
    const format = CB.recordFormat(true);
    let rec;
    try { rec = new MediaRecorder(new MediaStream(tracks), Object.assign({ videoBitsPerSecond: 12000000 }, format.mime ? { mimeType: format.mime } : {})); }
    catch (_) { return toast('This PC could not start recording.', true); }
    const ext = rec.mimeType ? (/mp4/i.test(rec.mimeType) ? 'mp4' : 'webm') : format.ext;
    const id = 'l' + CB.rand();
    let seq = 0, chain = Promise.resolve();
    const put = function (blob, last) {
      const url = '/api/rec?id=' + id + '&seq=' + (seq++) + '&ext=' + ext + (last ? '&last=1' : '');
      chain = chain.then(function () { return fetch(url, { method: 'POST', body: blob || new Blob([]) }).catch(function () {}); });
    };
    rec.ondataavailable = function (e) { if (e.data && e.data.size) put(e.data, false); };
    rec.onstop = function () { put(null, true); if (laptopRec === rec) laptopRec = null; render(); };
    rec.start(1000);
    laptopRec = rec;
    render();
  }
  function stopLaptopRec() {
    if (laptopRec && laptopRec.state !== 'inactive') { try { laptopRec.stop(); } catch (_) {} }
  }

  /* ------------------------------------------------------------ actions */

  function stopCount() { clearInterval(counting); counting = null; $('count').hidden = true; }
  function afterTimer(then) {
    if (counting) return stopCount(); // a second press cancels
    if (!prefs.timer) return then();
    let n = prefs.timer;
    $('count').hidden = false; $('count').textContent = n; sound('tick');
    counting = setInterval(function () { if (--n) { $('count').textContent = n; sound('tick'); } else { stopCount(); if (live) then(); } }, 1000);
  }
  function takePhoto() { if (live) afterTimer(function () { viewer.command('photo', { png: prefs.photo === 'png' }); }); }
  function toggleRecord() {
    if (!live) return;
    if (laptopRec) return stopLaptopRec();
    if (cam && cam.recording) return viewer.command('rec-stop');
    afterTimer(function () {
      if (prefs.recOn === 'pc') return startLaptopRec();
      if (cam && cam.canRecord === false) { toast('This phone cannot record by itself, so the PC is recording.'); return startLaptopRec(); }
      viewer.command('rec-start', { sound: prefs.recSound });
    });
  }
  function flip() { if (live && !recording()) viewer.command('flip'); }
  function refocus() { if (live && !recording()) { viewer.command('refocus'); toast('Focusing again'); } }
  const set = function (patch) { viewer.command('set', patch); };

  $('shutter').onclick = function () { if (recording() || mode === 'video') toggleRecord(); else takePhoto(); };
  $('mode').onclick = function (e) { const v = e.target.dataset.v; if (v && !recording()) { mode = v; render(); } };
  $('flip').onclick = flip;
  $('refocus').onclick = refocus;
  $('lens').onchange = function () { viewer.command('lens', { id: this.value }); this.blur(); };
  $('quality').onchange = function () { set({ quality: this.value }); this.blur(); };
  $('fps').onchange = function () { set({ fps: Number(this.value) }); this.blur(); };
  let zoomTimer = null;
  $('zoom').oninput = function () {
    const v = Number(this.value);
    $('zoomText').textContent = (Math.round(v * 10) / 10) + '×';
    clearTimeout(zoomTimer);
    zoomTimer = setTimeout(function () { zoomTimer = null; set({ zoom: v }); }, 60);
  };
  $('torch').onclick = function () { set({ torch: !(cam && cam.torch) }); };
  $('micBtn').onclick = function () { set({ mic: !(cam && cam.mic) }); };
  $('timerBtn').onclick = function () { savePrefs({ timer: { 0: 3, 3: 10, 10: 0 }[prefs.timer] }); };
  $('mirror').onclick = function () { saveSettings({ mirror: !settings.mirror }); };
  $('fill').onclick = function () { saveSettings({ fill: !settings.fill }); };
  $('sharpen').onclick = function () { saveSettings({ sharpen: !settings.sharpen }); };
  $('listen').onclick = function () { video.muted = !video.muted; if (!video.muted) { video.play().catch(function () {}); toast('Use headphones, or the call may hear an echo.'); } render(); };
  $('gridBtn').onclick = function () { savePrefs({ grid: !prefs.grid }); };
  $('full').onclick = function () { if (document.fullscreenElement) document.exitFullscreen(); else $('stage').requestFullscreen(); };
  $('emptyBtn').onclick = function () { go('Phone'); };
  $('openFolder').onclick = function () { open('link=folder'); };
  function report() { fetch('/api/report').then(function (r) { return r.json(); }).then(function (r) { copy(r.text, 'Problem report'); }).catch(oops); }
  $('report').onclick = report;

  // Space takes a photo, unless the user is moving through the buttons with Tab.
  let tabbing = false;
  document.addEventListener('pointerdown', function () { tabbing = false; }, true);
  document.addEventListener('keydown', function (e) {
    if (e.key === 'Tab') tabbing = true;
    if (e.ctrlKey || e.metaKey || e.altKey || e.repeat || $('ask').open) return;
    const tag = (e.target && e.target.tagName) || '';
    if (tag === 'SELECT' || tag === 'INPUT') return;
    const k = e.key.toLowerCase();
    if (k === ' ') { if (tag === 'BUTTON' && tabbing) return; e.preventDefault(); takePhoto(); }
    else if (k === 'r') toggleRecord();
    else if (k === 'f') flip();
    else if (k === 'm') $('mirror').click();
    else if (k === 'a') refocus();
    else if (k === 'h' && webcam && webcam.running) hideMe(!hidden);
  });
  document.addEventListener('keyup', function (e) { if (e.key === ' ' && e.target.tagName === 'BUTTON' && !tabbing) e.preventDefault(); });

  /* ------------------------------------------------------------ settings */

  const pref = function (k) { return { get: function () { return prefs[k]; }, set: function (v) { savePrefs({ [k]: v }); if (k === 'photo' || k === 'recSound') tellPhone(); } }; };
  const pic = function (k) { return { get: function () { return settings[k]; }, set: function (v) { saveSettings({ [k]: v }); } }; };
  const phone = function (k, get) { return { phone: true, get: function () { return cam ? (get ? get() : cam[k]) : null; }, set: function (v) { set({ [k]: v }); } }; };
  const T = 'toggle', P = 'pick', S = 'slide', B = 'button', K = 'key';
  const row = function (name, text, kind, link, x) { return Object.assign({ name: name, text: text, kind: kind, x: x }, link); };
  const SETTINGS = {
    General: ['How the app looks and behaves.', [
      row('Theme', 'Auto follows your Windows light or dark mode.', P, pref('theme'), [['Auto', 'Auto'], ['Light', 'Light'], ['Dark', 'Dark']]),
      row('Always on top', 'Keep this window above your call.', T, pref('onTop')),
      row('Keep the PC awake', 'No sleep while the phone is live.', T, pref('awake')),
      row('Sounds', 'Shutter click, timer and connect sound.', T, pref('sounds'))]],
    Webcam: ['What Meet, Zoom and Teams receive.', [
      row('Webcam', 'Shows up as "Camvoy Camera" in your call apps.', B, { run: function () { if (webcam && webcam.running) toast('The webcam is on'); else setCamera('install'); } }, function () { return webcam && webcam.running ? 'On' : 'Turn on'; }),
      row('Fill the frame', 'Trims the edges, so there are no black bars.', T, pic('fill')),
      row('Mirror', 'Flips the picture left to right.', T, pic('mirror')),
      row('When you hide', 'What your call sees after Hide me.', P, pref('hideBlack'), [['Card', false], ['Black', true]]),
      row('Test picture', 'Sends colour bars to your call for 1 minute.', B, { run: function () { testPicture(!testing); } }, function () { return testing ? 'Stop' : 'Send'; }),
      row('Check what the call gets', 'Saves the exact picture Camvoy sends.', B, { run: checkCall }, 'Save'),
      row('Remove webcam', 'Do this before you uninstall Camvoy.', B, { run: function () { ask('Remove the webcam?', 'Call apps will no longer find Camvoy Camera. You can turn it on again at any time.', 'Remove', function () { setCamera('remove'); }); }, off: function () { return !webcam || !webcam.installed; } }, 'Remove')]],
    Picture: ['Changes your call picture straight away.', [
      row('Brightness', 'Helps in a dark room.', S, pic('bright')),
      row('Contrast', 'Stronger lights and darks.', S, pic('contrast')),
      row('Colour', 'Lower is softer, -50 is black and white.', S, pic('colour')),
      row('Warmth', 'Lower is cooler, higher is warmer.', S, pic('warm')),
      row('Sharpen', 'A light edge boost.', T, pic('sharpen')),
      row('Turn the picture', 'If your stand holds the phone the other way.', P, pic('rotate'), [['0°', 0], ['90°', 90], ['180°', 180], ['270°', 270]]),
      row('Grid', 'Lines on your preview only. Your call never sees them.', T, pref('grid')),
      row('Start fresh', 'Puts the four sliders back to 0.', B, { run: function () { saveSettings({ bright: 0, contrast: 0, colour: 0, warm: 0 }); drawSettings(); } }, 'Reset picture')]],
    Phone: ['How the phone camera behaves. Connect your phone to change these.', [
      row('Camera', 'The phone remembers this for next time.', P, { phone: true, get: function () { return cam && cam.facing; }, set: function (v) { if (cam && cam.facing !== v) flip(); } }, [['Back', 'environment'], ['Front', 'user']]),
      row('Quality', 'Lower it if the phone gets hot.', P, phone('quality'), [['720p', '720p'], ['1080p', '1080p'], ['4K', '4k']]),
      row('Smoothness', 'Pictures a second.', P, phone('fps'), [['30', 30], ['60', 60]]),
      row('WiFi use', 'Light helps on weak WiFi.', P, phone('wifi'), [['Light', 'Light'], ['Normal', 'Normal'], ['Best', 'Best']]),
      row('Automatic focus', 'Turn off to set the focus by hand. Many phones, iPhones too, do not let a web page do this.', T, { phone: true, get: function () { return cam ? cam.focus == null : null; }, set: function (v) { set({ focus: v ? null : (cam.caps.focus.min + cam.caps.focus.max) / 2 }); }, off: function () { return !(cam && cam.caps && cam.caps.focus); } }),
      row('Focus by hand', 'Near to far.', 'range', { phone: true, get: function () { return cam && cam.focus; }, set: function (v) { set({ focus: v }); }, off: function () { return !(cam && cam.caps && cam.caps.focus && cam.focus != null); }, lim: function () { return cam && cam.caps && cam.caps.focus || { min: 0, max: 1, step: 0.01 }; } }),
      row('Dim the phone screen', 'After 1 minute, to save battery.', T, phone('autoDim')),
      row('Phone microphone', 'Used for videos and for listening here.', T, phone('mic'))]],
    Capture: ['Photos and videos.', [
      row('Save to', function () { return folder; }, B, { run: function () {
        post('/api/pick-folder').then(function (r) { if (r.error) return toast(r.error, true); if (r.folder !== folder) { folder = r.folder; toast('Saving there from now on'); loadSaved(); } drawSettings(); }).catch(oops); } }, 'Change'),
      row('Timer', 'Seconds to get ready.', P, pref('timer'), [['Off', 0], ['3', 3], ['10', 10]]),
      row('Photo type', 'PNG is bigger, with no loss.', P, pref('photo'), [['JPG', 'jpg'], ['PNG', 'png']]),
      row('Record on', 'The phone gives the best quality.', P, pref('recOn'), [['Phone', 'phone'], ['PC', 'pc']]),
      row('Record sound', 'From the phone microphone.', T, pref('recSound')),
      row('Sort into month folders', 'For example 2026-12.', T, pref('months'))]],
    Shortcuts: ['Work while the Camvoy window is active.', [
      row('Take a photo', 'Uses the timer, if it is on.', K, {}, 'Space'), row('Record or stop', 'Uses the place set in Capture.', K, {}, 'R'),
      row('Flip camera', 'Front or back.', K, {}, 'F'), row('Focus again', 'Makes the phone focus fresh.', K, {}, 'A'),
      row('Mirror', 'Flips the call picture.', K, {}, 'M'), row('Hide me', 'Your call sees a card instead.', K, {}, 'H')]],
    Help: ['Fix a problem or start fresh.', [
      row('Problem report', 'Copies the log, so you can send it to the developer.', B, { run: report }, 'Copy'),
      row('Windows camera permission', 'Opens the right page in Windows Settings.', B, { run: function () { open('link=camera'); } }, 'Open'),
      row('New phone link', 'The old code stops working. You scan the new one.', B, { run: newLink }, 'Reset link'),
      row('App log', 'A record of connections and errors.', B, { run: function () { open('link=log'); } }, 'Open')]],
  };

  Object.keys(SETTINGS).forEach(function (name) {
    const b = el('button', '', name);
    b.onclick = function () { tab = name; drawSettings(); $('rows').parentNode.scrollTop = 0; };
    $('tabs').appendChild(b);
  });
  function drawSettings() {
    all('#tabs button').forEach(function (b) { b.classList.toggle('on', b.textContent === tab); b.setAttribute('aria-pressed', b.textContent === tab); });
    $('tabName').textContent = tab; $('tabText').textContent = SETTINGS[tab][0];
    const box = $('rows'); box.textContent = '';
    SETTINGS[tab][1].forEach(function (r) {
      const line = el('div', 'srow'), words = el('div'), val = r.get ? r.get() : null;
      const off = r.phone && (!live || !cam) || r.off && r.off();
      line.classList.toggle('off', !!off);
      words.appendChild(el('b', '', r.name)); words.appendChild(el('span', 'tx', typeof r.text === 'function' ? r.text() : r.text));
      line.appendChild(words);
      let c;
      const put = function (v) { r.set(v); if (!r.phone) drawSettings(); };
      if (r.kind === T) {
        c = el('button', 'swbtn'); c.appendChild(el('i', 'sw')); c.setAttribute('aria-pressed', !!val); c.setAttribute('aria-label', r.name);
        c.onclick = function () { put(!val); };
      } else if (r.kind === P) {
        c = el('div', 'seg'); c.setAttribute('role', 'group'); c.setAttribute('aria-label', r.name);
        r.x.forEach(function (o) { const b = el('button', o[1] === val ? 'on' : '', o[0]); b.setAttribute('aria-pressed', o[1] === val); b.disabled = !!off; b.onclick = function () { put(o[1]); }; c.appendChild(b); });
      } else if (r.kind === S || r.kind === 'range') {
        c = el('label', 'slide');
        const i = el('input'), o = el('output'), lim = r.lim ? r.lim() : { min: -50, max: 50, step: 1 };
        i.type = 'range'; i.min = lim.min; i.max = lim.max; i.step = lim.step; i.value = val == null ? 0 : val; i.disabled = !!off; i.setAttribute('aria-label', r.name);
        const show = function () { o.textContent = r.kind === S ? (i.value > 0 ? '+' : '') + i.value : ''; };
        i.oninput = function () { show(); r.set(Number(i.value)); };
        i.ondblclick = function () { if (r.kind === S) { i.value = 0; i.oninput(); } };
        show(); c.appendChild(i); c.appendChild(o);
      } else if (r.kind === B) {
        c = el('button', 'btn', typeof r.x === 'function' ? r.x() : r.x); c.onclick = r.run;
      } else c = el('kbd', '', r.x);
      if (c.tagName === 'BUTTON') c.disabled = !!off;
      line.appendChild(c); box.appendChild(line);
    });
  }
  // Redraw when the phone or webcam changes, but never under the user's finger.
  function refreshSettings() {
    if (document.body.dataset.page !== 'Settings') return;
    const a = document.activeElement;
    if (a && a.type === 'range') return;
    const at = a && $('rows').contains(a) ? Array.prototype.indexOf.call($('rows').querySelectorAll('button'), a) : -1;
    drawSettings();
    if (at >= 0) { const b = $('rows').querySelectorAll('button')[at]; if (b) b.focus({ preventScroll: true }); }
  }
  $('resetAll').onclick = function () {
    ask('Reset all settings?', 'Everything goes back to how it was when you first opened Camvoy. Your photos, videos and phone link stay.', 'Reset', function () {
      post('/api/reset-settings').then(function (r) { prefs = r.prefs; settings = r.settings; worker.postMessage({ view: settings }); savePrefs({}); fit(); drawSettings(); toast('Settings are back to normal'); }).catch(oops);
    });
  };

  /* ---------------------------------------------------------- phone link */

  let urls = [];
  function showUrl(url) {
    $('phoneUrl').textContent = url;
    try {
      const qr = qrcode(0, 'M');
      qr.addData(url); qr.make();
      $('qr').innerHTML = qr.createSvgTag({ cellSize: 4, margin: 0, scalable: true });
    } catch (_) { $('qr').textContent = ''; }
  }
  function showUrls(list) {
    if (JSON.stringify(list) === JSON.stringify(urls)) return;
    urls = list || [];
    const sel = $('addr');
    sel.hidden = urls.length < 2;
    sel.textContent = '';
    $('copyUrl').disabled = !urls.length;
    if (!urls.length) { $('phoneUrl').textContent = 'No WiFi address found. Connect this PC to WiFi.'; $('qr').textContent = ''; return; }
    urls.forEach(function (u, i) { sel.add(new Option(u.name + ' (' + u.address + ')', String(i))); });
    showUrl(urls[0].url);
  }
  function loadInfo() {
    fetch('/api/info').then(function (r) { return r.json(); }).then(function (info) {
      $('version').textContent = 'Version ' + info.version;
      showUrls(info.urls || []);
    }).catch(function () {});
  }
  function newLink() {
    ask('Make a new code?', 'The old code and link stop working at once. A connected phone is sent away and must scan the new code.', 'Make new code', function () {
      post('/api/new-link').then(function (r) { showUrls(r.urls || []); go('Phone'); toast('New code is ready'); }).catch(oops);
    });
  }
  $('newLink').onclick = newLink;
  $('addr').onchange = function () { const u = urls[Number(this.value)]; if (u) showUrl(u.url); };
  $('copyUrl').onclick = function () { copy($('phoneUrl').textContent, 'Link'); };
  loadInfo();
  setInterval(loadInfo, 10000);

  /* --------------------------------------------------------- saved files */

  let items = [];
  function tile(item) {
    const b = el('button', 'file ' + item.kind), t = el('span');
    if (item.kind === 'photo') {
      const img = el('img'); img.loading = 'lazy'; img.alt = ''; img.src = '/captures/' + encodeURIComponent(item.name); b.appendChild(img);
    } else {
      const s = document.createElementNS('http://www.w3.org/2000/svg', 'svg'); s.setAttribute('viewBox', '0 0 24 24'); s.setAttribute('class', 'play'); s.innerHTML = '<path d="M7 4.5v15l12-7.5z"/>'; b.appendChild(s);
    }
    t.appendChild(el('b', '', item.kind === 'photo' ? 'Photo' : 'Video, ' + size(item.size)));
    t.appendChild(document.createTextNode(when(item.time)));
    b.appendChild(t);
    b.title = item.name + ' (' + size(item.size) + ')';
    b.onclick = function () { open('file=' + encodeURIComponent(item.name)); };
    return b;
  }
  function drawSaved() {
    const few = $('latest'), grid = $('files');
    few.textContent = ''; grid.textContent = '';
    items.slice(0, 2).forEach(function (i) { few.appendChild(tile(i)); });
    if (!items.length) few.appendChild(el('p', '', 'Photos and videos you take show up here.'));
    all('#filter button').forEach(function (b) { b.classList.toggle('on', b.dataset.v === filter); });
    const shown = items.filter(function (i) { return filter === 'all' || i.kind === filter; });
    if (document.body.dataset.page === 'Saved') shown.forEach(function (i) { grid.appendChild(tile(i)); });
    $('noFiles').hidden = shown.length > 0;
  }
  function loadSaved() {
    fetch('/api/captures').then(function (r) { return r.json(); }).then(function (d) { items = d.items; if (d.dir) folder = d.dir; drawSaved(); }).catch(function () {});
  }
  $('filter').onclick = function (e) { if (e.target.dataset.v) { filter = e.target.dataset.v; drawSaved(); } };

  go('Live');
  paint(); loadSaved(); fit(); render();
})();
