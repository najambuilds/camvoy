/* Phone side: opens the camera and sends it to the PC. */
(function () {
  'use strict';

  const KEY = new URLSearchParams(location.search).get('k') || '';
  const ID = 'cam-' + CB.rand();
  const api = function (p) { return CB.withKey(p, KEY); };

  const QUALITY = {
    '720p': { w: 1280, h: 720, bitrate: 6000000 },
    '1080p': { w: 1920, h: 1080, bitrate: 12000000 },
    '4k': { w: 3840, h: 2160, bitrate: 25000000 },
  };

  const $ = function (id) { return document.getElementById(id); };
  const preview = $('preview');

  const saved = (function () { try { return JSON.parse(localStorage.getItem('camvoy') || '{}'); } catch (_) { return {}; } })();
  const pick = function (v, list, d) { return list.indexOf(v) >= 0 ? v : d; };
  // Settings that live on this phone.
  const own = {
    theme: pick(saved.theme, ['Auto', 'Light', 'Dark'], 'Auto'), wifi: pick(saved.wifi, ['Light', 'Normal', 'Best'], 'Normal'),
    timer: pick(saved.timer, [0, 3, 10], 0), grid: saved.grid === true, mirror: saved.mirror !== false, autoDim: saved.autoDim !== false, started: saved.started === true,
  };
  const WIFI = { Light: 0.45, Normal: 1, Best: 1.6 };
  function bitrate() { return Math.round(QUALITY[state.quality].bitrate * WIFI[own.wifi]); }
  let pcName = 'your PC', pcInfo = { hide: false, photo: 'jpg', sound: true };
  const state = {
    facing: saved.facing === 'user' ? 'user' : 'environment',
    quality: QUALITY[saved.quality] ? saved.quality : '1080p',
    fps: saved.fps === 60 ? 60 : 30,
    mic: false, recording: false, zoom: null, torch: false,
    caps: { zoom: null, torch: false, focus: null },
    lens: '', lenses: [], focus: null, // focus: null = the phone focuses by itself
    width: 0, height: 0,
    canRecord: typeof window.MediaRecorder !== 'undefined',
  };
  function remember() {
    try { localStorage.setItem('camvoy', JSON.stringify(Object.assign({ facing: state.facing, quality: state.quality, fps: state.fps }, own))); } catch (_) {}
  }

  let stream = null, videoTrack = null, audioTrack = null;
  let hub = null;
  const viewerIds = new Set();
  const peers = new Map(); // viewer id -> { pc, videoSender, pendingIce }
  let switching = false;
  let stopped = false;

  /* ------------------------------------------------------------ camera */

  function videoConstraints(facing) {
    const q = QUALITY[state.quality];
    const c = { width: { ideal: q.w }, height: { ideal: q.h }, frameRate: { ideal: state.fps } };
    if (state.lens) c.deviceId = { exact: state.lens }; else c.facingMode = { ideal: facing };
    return c;
  }

  function explain(err) {
    const name = (err && err.name) || '';
    if (!navigator.mediaDevices || !navigator.mediaDevices.getUserMedia) {
      return 'This page cannot reach the camera. Open it with the link from the PC (scan the code again).';
    }
    if (name === 'NotAllowedError' || name === 'SecurityError') {
      return 'Camera access was blocked. Tap the "aA" button in the address bar, choose Website Settings, set Camera to Allow, then reload this page.';
    }
    if (name === 'NotFoundError' || name === 'OverconstrainedError') return 'No camera was found on this device.';
    if (name === 'NotReadableError' || name === 'AbortError') return 'Another app is using the camera. Close it and try again.';
    return 'The camera could not start. ' + ((err && err.message) || '');
  }

  function readTrack() {
    const s = videoTrack.getSettings ? videoTrack.getSettings() : {};
    if (s.facingMode === 'user' || s.facingMode === 'environment') state.facing = s.facingMode;
    state.width = preview.videoWidth || s.width || 0;
    state.height = preview.videoHeight || s.height || 0;
    let caps = {};
    try { caps = videoTrack.getCapabilities ? videoTrack.getCapabilities() : {}; } catch (_) {}
    state.caps = {
      zoom: caps.zoom && caps.zoom.max > caps.zoom.min ? { min: caps.zoom.min, max: caps.zoom.max, step: caps.zoom.step || 0.1 } : null,
      torch: !!caps.torch,
      focus: caps.focusMode && caps.focusMode.indexOf('manual') >= 0 && caps.focusDistance && caps.focusDistance.max > caps.focusDistance.min
        ? { min: caps.focusDistance.min, max: caps.focusDistance.max, step: caps.focusDistance.step || 0.01 } : null,
    };
    state.focus = null;
    state.lensNow = s.deviceId || '';
    state.softBackground = s.backgroundBlur === true; // the iPhone's own Portrait effect
    listLenses();
    state.zoom = state.caps.zoom ? (s.zoom || state.caps.zoom.min) : null;
    showMeta(); draw();
  }

  async function listLenses() {
    try {
      const all = (await navigator.mediaDevices.enumerateDevices()).filter(function (d) { return d.kind === 'videoinput' && d.deviceId; });
      const list = all.map(function (d, i) { return { id: d.deviceId, name: d.label || 'Camera ' + (i + 1) }; });
      if (JSON.stringify(list) !== JSON.stringify(state.lenses)) { state.lenses = list; pushState(); }
    } catch (_) {}
  }

  // Focus again: ask the camera directly where the browser allows it, otherwise
  // reopen the camera, which makes the phone focus from the start.
  async function refocus() {
    let modes = [];
    try { modes = videoTrack.getCapabilities().focusMode || []; } catch (_) {}
    if (modes.indexOf('single-shot') >= 0) {
      try {
        await videoTrack.applyConstraints({ advanced: [{ focusMode: 'single-shot' }] });
        state.focus = null; pushState();
        return;
      } catch (_) {}
    }
    await restartVideo(state.facing);
  }

  function showMeta() {
    $('meta').textContent = state.quality.replace('k', 'K') + ' · ' + state.fps + ' fps';
    $('tip').hidden = !(state.height > state.width) || pcInfo.hide;
  }

  function watchTrack(track) {
    track.onended = function () {
      // iOS ends the camera when the page goes to the background.
      if (!stopped && track === videoTrack && document.visibilityState === 'visible') restartVideo(state.facing);
    };
  }

  async function startCamera() {
    if (!navigator.mediaDevices || !navigator.mediaDevices.getUserMedia) throw new Error('no-media');
    let s;
    try {
      s = await navigator.mediaDevices.getUserMedia({ video: videoConstraints(state.facing), audio: true });
    } catch (first) {
      // Microphone refused or missing: carry on with picture only.
      try { s = await navigator.mediaDevices.getUserMedia({ video: videoConstraints(state.facing), audio: false }); }
      catch (_) { throw first; }
    }
    stream = s;
    videoTrack = s.getVideoTracks()[0];
    audioTrack = s.getAudioTracks()[0] || null;
    state.mic = !!audioTrack;
    try { videoTrack.contentHint = 'motion'; } catch (_) {}
    watchTrack(videoTrack);
    preview.srcObject = stream;
    try { await preview.play(); } catch (_) {}
    readTrack();
  }

  async function restartVideo(facing) {
    if (switching || stopped) return;
    switching = true;
    const old = videoTrack;
    try {
      if (old) { old.onended = null; old.stop(); stream.removeTrack(old); } // iOS: one camera at a time
      let fresh;
      try {
        fresh = await navigator.mediaDevices.getUserMedia({ video: videoConstraints(facing), audio: false });
        state.facing = facing;
      } catch (_) {
        state.lens = '';
        fresh = await navigator.mediaDevices.getUserMedia({ video: videoConstraints(state.facing), audio: false });
        notice('The phone could not switch camera.');
      }
      videoTrack = fresh.getVideoTracks()[0];
      try { videoTrack.contentHint = 'motion'; } catch (_) {}
      watchTrack(videoTrack);
      stream.addTrack(videoTrack);
      state.torch = false;
      preview.srcObject = stream;
      try { await preview.play(); } catch (_) {}
      for (const peer of peers.values()) {
        if (peer.videoSender) { try { await peer.videoSender.replaceTrack(videoTrack); } catch (_) {} }
      }
      readTrack();
      remember();
    } catch (err) {
      fail(explain(err));
    } finally {
      switching = false;
      pushState();
    }
  }

  async function applyQuality() {
    const q = QUALITY[state.quality];
    try {
      await videoTrack.applyConstraints({ width: { ideal: q.w }, height: { ideal: q.h }, frameRate: { ideal: state.fps } });
      readTrack();
    } catch (_) {
      await restartVideo(state.facing);
    }
    tuneAll();
    remember();
    pushState();
  }

  /* ---------------------------------------------------------- streaming */

  function preferH264(pc) {
    // iPhones encode H.264 in hardware: faster and cooler than software codecs.
    try {
      const tr = pc.getTransceivers().find(function (t) { return t.sender && t.sender.track && t.sender.track.kind === 'video'; });
      if (!tr || !tr.setCodecPreferences) return;
      const caps = (window.RTCRtpReceiver && RTCRtpReceiver.getCapabilities && RTCRtpReceiver.getCapabilities('video')) || null;
      if (!caps || !caps.codecs) return;
      const first = caps.codecs.filter(function (c) { return /h264/i.test(c.mimeType); });
      if (!first.length) return;
      const rest = caps.codecs.filter(function (c) { return !/h264/i.test(c.mimeType); });
      tr.setCodecPreferences(first.concat(rest));
    } catch (_) {}
  }

  async function tune(peer) {
    if (!peer.videoSender) return;
    try {
      const p = peer.videoSender.getParameters();
      if (!p.encodings || !p.encodings.length) return;
      p.encodings[0].maxBitrate = bitrate();
      p.encodings[0].maxFramerate = state.fps;
      p.encodings[0].scaleResolutionDownBy = 1;
      // Under load keep the picture sharp and drop frames instead of blurring.
      p.degradationPreference = 'maintain-resolution';
      await peer.videoSender.setParameters(p);
    } catch (_) {}
  }
  function tuneAll() { for (const peer of peers.values()) tune(peer); }

  // The PC answers with "level 3.1", a limit meant for 720p. Apple's encoder obeys
  // it: 1080p gets starved to about 13 pictures a second with weak compression,
  // which looks like blur. The PC can play much more, so ask for level 5.1. Also
  // start high and never sink to a mushy bitrate on a home WiFi.
  function liftLimits(sdp) {
    try {
      const max = bitrate() / 1000;
      const extra = ';x-google-start-bitrate=' + Math.round(max / 2) + ';x-google-min-bitrate=' + Math.round(max / 5) + ';x-google-max-bitrate=' + Math.round(max);
      const parts = sdp.split(/(?=^m=)/m);
      for (let i = 0; i < parts.length; i++) {
        if (parts[i].indexOf('m=video') !== 0) continue;
        parts[i] = parts[i].replace(/^(a=fmtp:\d+ )(.*)$/gm, function (line, head, params) {
          if (/apt=/.test(params) || /x-google-/.test(params)) return line;
          params = params.replace(/\s+$/, '').replace(/(profile-level-id=[0-9a-f]{4})([0-9a-f]{2})/i, function (all, profile, level) {
            return parseInt(level, 16) < 0x33 ? profile + '33' : all;
          });
          return head + params + extra;
        });
      }
      return parts.join('');
    } catch (_) { return sdp; }
  }

  function dropPeer(vid) {
    const peer = peers.get(vid);
    if (!peer) return;
    peers.delete(vid);
    try { peer.pc.close(); } catch (_) {}
    showLink();
    tuneAll();
  }

  async function connectViewer(vid) {
    if (!videoTrack || stopped) return;
    dropPeer(vid);
    const pc = new RTCPeerConnection({ iceServers: [] });
    const peer = { pc: pc, videoSender: null, pendingIce: [] };
    peers.set(vid, peer);
    peer.videoSender = pc.addTrack(videoTrack, stream);
    if (audioTrack) pc.addTrack(audioTrack, stream);
    preferH264(pc);
    pc.onicecandidate = function (e) { if (e.candidate) hub.send(vid, { type: 'ice', candidate: e.candidate }); };
    pc.onconnectionstatechange = function () {
      if (peers.get(vid) !== peer) return;
      showLink();
      if (pc.connectionState === 'connected') tuneAll();
      if (pc.connectionState === 'failed' && viewerIds.has(vid)) setTimeout(function () { if (viewerIds.has(vid)) connectViewer(vid); }, 600);
    };
    try {
      const offer = await pc.createOffer();
      await pc.setLocalDescription(offer);
      hub.send(vid, { type: 'offer', sdp: pc.localDescription });
      hub.send(vid, { type: 'state', state: snapshot() });
    } catch (err) {
      console.error(err);
    }
  }

  function showLink() {
    let live = 0;
    for (const peer of peers.values()) if (peer.pc.connectionState === 'connected') live++;
    document.body.classList.toggle('live', live > 0);
    $('linkText').textContent = pcInfo.hide && live ? 'Hidden in your call' : live > 0 ? 'Live on ' + pcName : 'Waiting for ' + pcName;
    $('dimText').textContent = live > 0 ? 'Still live on ' + pcName : 'Waiting for ' + pcName;
  }

  function snapshot() {
    return {
      facing: state.facing, quality: state.quality, fps: state.fps, mic: state.mic, micOff: !!audioTrack && !state.mic,
      wifi: own.wifi, autoDim: own.autoDim, device: /iPhone/.test(navigator.userAgent) ? 'iPhone' : /iPad|Macintosh/.test(navigator.userAgent) && navigator.maxTouchPoints > 1 ? 'iPad' : /Android/.test(navigator.userAgent) ? 'Android phone' : 'Phone',
      recording: state.recording, recElapsed: state.recording ? Date.now() - recStarted : 0,
      zoom: state.zoom, torch: state.torch, caps: state.caps,
      lens: state.lensNow, lenses: state.lenses, focus: state.focus, softBackground: state.softBackground,
      width: state.width, height: state.height, canRecord: state.canRecord,
      sending: sending,
    };
  }
  function pushState() { if (hub) hub.send('viewers', { type: 'state', state: snapshot() }); }
  function notice(text) { say(text); if (hub) hub.send('viewers', { type: 'notice', text: text }); }

  /* What the phone is really sending right now, so the PC can show it. */
  let sending = null, lastBytes = null;
  setInterval(async function () {
    let main = null;
    for (const peer of peers.values()) {
      if (peer.pc.connectionState !== 'connected') continue;
      main = peer;
    }
    let now = null;
    if (main && main.videoSender) {
      try {
        const report = await main.videoSender.getStats();
        const codecs = {};
        report.forEach(function (s) { if (s.type === 'codec') codecs[s.id] = s; });
        report.forEach(function (s) {
          if (s.type !== 'outbound-rtp' || (s.kind && s.kind !== 'video')) return;
          const was = lastBytes, c = codecs[s.codecId] || {};
          lastBytes = { t: s.timestamp, b: s.bytesSent || 0, f: s.framesEncoded || 0, q: s.qpSum || 0 };
          const df = was ? lastBytes.f - was.f : 0;
          now = {
            width: s.frameWidth || 0, height: s.frameHeight || 0,
            fps: Math.round(s.framesPerSecond || 0), limit: s.qualityLimitationReason || '',
            mbps: was && lastBytes.t > was.t && lastBytes.b >= was.b ? Math.round((lastBytes.b - was.b) * 8 / (lastBytes.t - was.t) / 100) / 10 : 0,
            qp: df > 0 ? Math.round((lastBytes.q - was.q) / df) : 0, // lower = finer picture
            codec: String(c.mimeType || '').replace('video/', '') + ' ' + ((/profile-level-id=([0-9a-f]+)/i.exec(c.sdpFmtpLine || '') || [])[1] || ''),
          };
        });
      } catch (_) {}
    }
    if (JSON.stringify(now) !== JSON.stringify(sending)) { sending = now; pushState(); }
  }, 2000);

  /* -------------------------------------------------------------- photo */

  async function takePhoto(png) {
    if (!preview.videoWidth) return notice('The camera is not ready yet.');
    const canvas = document.createElement('canvas');
    canvas.width = preview.videoWidth;
    canvas.height = preview.videoHeight;
    canvas.getContext('2d').drawImage(preview, 0, 0, canvas.width, canvas.height);
    const flash = $('flash');
    flash.classList.remove('go'); void flash.offsetWidth; flash.classList.add('go');
    const blob = await new Promise(function (resolve) { canvas.toBlob(resolve, png ? 'image/png' : 'image/jpeg', 0.95); });
    if (!blob) return notice('The phone could not take the photo.');
    try {
      const res = await fetch(api('/api/photo'), { method: 'POST', headers: { 'Content-Type': blob.type }, body: blob });
      if (!res.ok) throw new Error('upload');
      say('Photo saved on your PC');
    } catch (_) {
      notice('The photo could not be sent to the PC.');
    }
  }

  /* ---------------------------------------------------------- recording */

  let recorder = null, recId = '', recSeq = 0, recExt = 'mp4', recChain = Promise.resolve(), recStarted = 0;

  function sendChunk(blob, last) {
    const url = api('/api/rec?id=' + recId + '&seq=' + (recSeq++) + '&ext=' + recExt + (last ? '&last=1' : ''));
    recChain = recChain.then(async function () {
      for (let attempt = 0; attempt < 5; attempt++) {
        try {
          const res = await fetch(url, { method: 'POST', body: blob || new Blob([]) });
          if (res.ok) return;
        } catch (_) {}
        await new Promise(function (r) { setTimeout(r, 400 * (attempt + 1)); });
      }
      notice('Part of the recording could not reach the PC. Check the WiFi.');
    });
  }

  function startRecording(withSound) {
    if (recorder) return;
    if (!state.canRecord) return notice('This phone browser cannot record. Set "Record on" to PC.');
    const tracks = [videoTrack];
    if (withSound !== false && state.mic && audioTrack && audioTrack.readyState === 'live') tracks.push(audioTrack);
    const format = CB.recordFormat();
    const options = { videoBitsPerSecond: Math.round(QUALITY[state.quality].bitrate * 1.5) };
    if (format.mime) options.mimeType = format.mime;
    try {
      recorder = new MediaRecorder(new MediaStream(tracks), options);
    } catch (err) {
      recorder = null;
      return notice('The phone could not start recording. Set "Record on" to PC.');
    }
    recExt = recorder.mimeType ? (/mp4/i.test(recorder.mimeType) ? 'mp4' : 'webm') : format.ext;
    recId = 'r' + CB.rand();
    recSeq = 0;
    recChain = Promise.resolve();
    recorder.ondataavailable = function (e) { if (e.data && e.data.size) sendChunk(e.data, false); };
    recorder.onerror = function () { notice('Recording stopped because of an error on the phone.'); };
    recorder.onstop = function () {
      sendChunk(null, true);
      recorder = null;
      state.recording = false;
      pushState(); draw();
    };
    recorder.start(1000);
    sendChunk(null, false); // tells the PC to open the file now
    recStarted = Date.now();
    state.recording = true;
    pushState(); draw();
  }

  function stopRecording() {
    if (recorder && recorder.state !== 'inactive') { try { recorder.stop(); } catch (_) {} }
  }

  /* ----------------------------------------------------------- commands */

  async function onCommand(msg) { await doCommand(msg); draw(); }

  async function doCommand(msg) {
    switch (msg.action) {
      case 'reoffer': if (viewerIds.has(msg.from)) connectViewer(msg.from); break;
      case 'state': pushState(); break;
      case 'flip':
        if (state.recording) return notice('Stop the recording before switching camera.');
        state.lens = '';
        await restartVideo(state.facing === 'user' ? 'environment' : 'user');
        break;
      case 'refocus':
        if (state.recording) return notice('Stop the recording before focusing again.');
        await refocus();
        break;
      case 'lens':
        if (state.recording) return notice('Stop the recording before changing the lens.');
        if (!state.lenses.some(function (l) { return l.id === msg.id; })) return;
        state.lens = msg.id;
        await restartVideo(state.facing);
        break;
      case 'set':
        if (state.recording && (msg.quality || msg.fps)) return notice('Stop the recording before changing quality.');
        if (msg.quality && QUALITY[msg.quality]) state.quality = msg.quality;
        if (msg.fps === 30 || msg.fps === 60) state.fps = msg.fps;
        if (msg.quality || msg.fps) await applyQuality();
        if (WIFI[msg.wifi]) { own.wifi = msg.wifi; tuneAll(); remember(); pushState(); }
        if (typeof msg.autoDim === 'boolean') { own.autoDim = msg.autoDim; remember(); pushState(); }
        if (typeof msg.mic === 'boolean' && audioTrack) { audioTrack.enabled = state.mic = msg.mic; pushState(); }
        if (typeof msg.zoom === 'number' && state.caps.zoom) {
          try { await videoTrack.applyConstraints({ advanced: [{ zoom: msg.zoom }] }); state.zoom = msg.zoom; } catch (_) {}
          pushState();
        }
        if ('focus' in msg && state.caps.focus) {
          const by = typeof msg.focus === 'number' ? { focusMode: 'manual', focusDistance: msg.focus } : { focusMode: 'continuous' };
          try { await videoTrack.applyConstraints({ advanced: [by] }); state.focus = typeof msg.focus === 'number' ? msg.focus : null; } catch (_) {}
          pushState();
        }
        if (typeof msg.torch === 'boolean' && state.caps.torch) {
          try { await videoTrack.applyConstraints({ advanced: [{ torch: msg.torch }] }); state.torch = msg.torch; } catch (_) {}
          pushState();
        }
        break;
      case 'photo': await takePhoto(msg.png); break;
      case 'pc': pcInfo = { hide: !!msg.hide, photo: msg.photo, sound: msg.sound !== false }; showLink(); showMeta(); break;
      case 'rec-start': startRecording(msg.sound); break;
      case 'rec-stop': stopRecording(); break;
    }
  }

  function onHub(msg) {
    switch (msg.type) {
      case 'hello':
        viewerIds.clear();
        if (msg.pc) pcName = msg.pc;
        back();
        for (const vid of Array.from(peers.keys())) dropPeer(vid);
        (msg.viewers || []).forEach(function (vid) { viewerIds.add(vid); connectViewer(vid); });
        showLink();
        break;
      case 'viewer-join': viewerIds.add(msg.id); connectViewer(msg.id); break;
      case 'viewer-leave': viewerIds.delete(msg.id); dropPeer(msg.id); break;
      case 'answer': {
        const peer = peers.get(msg.from);
        if (!peer) break;
        peer.pc.setRemoteDescription({ type: 'answer', sdp: liftLimits(msg.sdp.sdp) })
          .catch(function () { return peer.pc.setRemoteDescription(msg.sdp); })
          .then(async function () {
            const queued = peer.pendingIce; peer.pendingIce = [];
            for (const c of queued) { try { await peer.pc.addIceCandidate(c); } catch (_) {} }
            tuneAll();
          }).catch(function (e) { console.error(e); });
        break;
      }
      case 'ice': {
        const peer = peers.get(msg.from);
        if (!peer) break;
        if (peer.pc.remoteDescription) peer.pc.addIceCandidate(msg.candidate).catch(function () {});
        else peer.pendingIce.push(msg.candidate);
        break;
      }
      case 'cmd': onCommand(msg).catch(function (e) { console.error(e); }); break;
      case 'reset': shutdown('A new code was made on the PC. Scan it to connect again.'); break;
      case 'replaced':
        shutdown('Another phone took over as the camera. Reload this page to use this phone again.');
        break;
    }
  }

  /* -------------------------------------------------------------- shell */

  let wake = null;
  async function keepAwake() {
    try {
      if ('wakeLock' in navigator && document.visibilityState === 'visible') wake = await navigator.wakeLock.request('screen');
    } catch (_) {}
  }

  function fail(text) {
    $('sheetTitle').textContent = 'Camera is off';
    $('sheetText').textContent = text;
    $('sheetText').classList.add('err');
    $('start').disabled = false;
    $('start').textContent = 'Try again';
    $('dim').hidden = true;
    go('Start');
  }

  function shutdown(text) {
    stopped = true;
    stopRecording();
    if (hub) hub.close();
    for (const vid of Array.from(peers.keys())) dropPeer(vid);
    if (stream) stream.getTracks().forEach(function (t) { t.onended = null; t.stop(); });
    fail(text);
    $('startBox').hidden = true;
    $('start').textContent = 'Start again';
    $('start').onclick = function () { location.reload(); };
  }

  let starting = false;
  async function begin() {
    if (starting) return;
    starting = true;
    $('start').disabled = true;
    $('start').textContent = 'Starting…';
    try {
      if (!KEY) throw { name: 'NoKey' };
      await startCamera();
    } catch (err) {
      starting = false;
      if (err && err.name === 'NoKey') return fail('This link is missing its key. Scan the code on the PC again.');
      return fail(explain(err));
    }
    starting = false;
    own.started = true; remember();
    $('start').disabled = false; $('start').textContent = 'Start camera'; $('sheetText').classList.remove('err');
    go('Camera');
    keepAwake(); showLink(); touched();
    if (!hub) hub = CB.hub('cam', ID, KEY, onHub, function (ok) { if (ok) back(); else lost(); });
  }

  /* ------------------------------------------------------------- screens */

  const tabs = Array.prototype.slice.call(document.querySelectorAll('nav button'));
  function go(page) {
    document.body.dataset.page = page;
    tabs.forEach(function (b) { b.classList.toggle('on', b.dataset.go === page); });
    draw();
  }
  tabs.forEach(function (b) { b.onclick = function () { go(b.dataset.go); }; });
  $('more').onclick = function () { go('Settings'); };

  let lostTimer = null, toastTimer = null;
  function lost() {
    if (stopped) return;
    document.body.classList.remove('live'); $('linkText').textContent = 'Looking for the PC…';
    // A short WiFi hiccup should not change the screen.
    if (!lostTimer) lostTimer = setTimeout(function () { if (!stopped) { $('dim').hidden = true; go('Lost'); } }, 4000);
  }
  function back() { clearTimeout(lostTimer); lostTimer = null; if (document.body.dataset.page === 'Lost') go('Camera'); }
  $('retry').onclick = function () { location.reload(); };

  function say(text) {
    const t = $('toast'), s = document.createElement('span');
    t.textContent = ''; s.textContent = text; t.appendChild(s);
    clearTimeout(toastTimer); toastTimer = setTimeout(function () { t.textContent = ''; }, 3500);
  }

  // Everything on the screen that depends on the state.
  function draw() {
    const c = document.body.classList;
    c.toggle('recording', state.recording); c.toggle('hiding', pcInfo.hide);
    $('rec').hidden = !state.recording; $('recordText').textContent = state.recording ? 'Stop' : 'Record';
    $('hidden').hidden = !pcInfo.hide; $('grid').hidden = !own.grid;
    preview.classList.toggle('flip', state.facing === 'user' && own.mirror);
    $('flip').disabled = state.recording; $('record').disabled = !state.canRecord;
    $('light').disabled = !state.caps.torch; $('light').classList.toggle('on', state.torch);
    $('mic').disabled = !audioTrack; $('mic').lastChild.textContent = !audioTrack ? 'No mic' : state.mic ? 'Mic on' : 'Mic off';
    $('hide').classList.toggle('on', pcInfo.hide); $('hide').lastChild.textContent = pcInfo.hide ? 'Show me' : 'Hide me';
    const z = state.caps.zoom, box = $('zooms');
    const steps = z ? [0.5, 1, 2, 3].filter(function (v) { return v >= z.min - 0.01 && v <= z.max + 0.01; }) : [];
    box.hidden = steps.length < 2 || pcInfo.hide; box.textContent = '';
    const near = steps.length ? steps.reduce(function (a, x) { return Math.abs(x - state.zoom) < Math.abs(a - state.zoom) ? x : a; }) : 0;
    steps.forEach(function (v) {
      const b = document.createElement('button'); b.type = 'button'; b.setAttribute('aria-label', 'Zoom ' + v + ' times');
      b.textContent = v === near ? Math.round((state.zoom || v) * 10) / 10 + '×' : String(v).replace('0.', '.');
      if (v === near) b.className = 'on';
      b.onclick = function () { onCommand({ action: 'set', zoom: v }); };
      box.appendChild(b);
    });
    if (document.body.dataset.page === 'Settings') drawSettings();
  }
  setInterval(function () {
    if (!state.recording) return;
    const s = Math.floor((Date.now() - recStarted) / 1000);
    $('recTime').textContent = Math.floor(s / 60) + ':' + String(s % 60).padStart(2, '0');
  }, 500);

  function paint() { if (own.theme === 'Auto') delete document.documentElement.dataset.theme; else document.documentElement.dataset.theme = own.theme; }
  function drawSettings() {
    const keep = function (k) { return function (v) { own[k] = v; remember(); paint(); draw(); pushState(); }; };
    const order = function (k) { return function (v) { onCommand({ action: 'set', [k]: v }); }; };
    const same = function (list) { return list.map(function (x) { return [x, x]; }); };
    const list = [
      ['set1', 'Theme', '', own.theme, same(['Auto', 'Light', 'Dark']), keep('theme')],
      ['set1', 'Quality', '', state.quality, [['720p', '720p'], ['1080p', '1080p'], ['4K', '4k']], order('quality')],
      ['set1', 'Smoothness', 'Pictures a second', state.fps, [['30', 30], ['60', 60]], order('fps')],
      ['set1', 'WiFi use', '', own.wifi, same(['Light', 'Normal', 'Best']), order('wifi')],
      ['set1', 'Timer', 'Seconds', own.timer, [['Off', 0], ['3', 3], ['10', 10]], keep('timer')],
      ['set2', 'Grid', 'Only you see it', own.grid, null, keep('grid')],
      ['set2', 'Mirror my preview', 'For the front camera', own.mirror, null, keep('mirror')],
      ['set2', 'Dim by itself', 'After 1 minute, saves battery', own.autoDim, null, order('autoDim')],
    ];
    const make = function (tag, cls, text) { const e = document.createElement(tag); if (cls) e.className = cls; if (text) e.textContent = text; if (tag === 'button') e.type = 'button'; return e; };
    $('set1').textContent = $('set2').textContent = '';
    list.forEach(function (r) {
      const row = make('div', 'row'), words = make('span');
      words.appendChild(make('b', '', r[1]));
      if (r[2]) words.appendChild(make('span', 'soft', r[2]));
      row.appendChild(words);
      if (r[4]) {
        const seg = make('div', 'seg'); seg.setAttribute('role', 'group'); seg.setAttribute('aria-label', r[1]);
        r[4].forEach(function (o) {
          const b = make('button', o[1] === r[3] ? 'on' : '', o[0]);
          b.setAttribute('aria-pressed', o[1] === r[3]); b.onclick = function () { r[5](o[1]); };
          seg.appendChild(b);
        });
        row.appendChild(seg);
      } else {
        const b = make('button', 'swbtn'); b.setAttribute('aria-pressed', r[3]); b.setAttribute('aria-label', r[1]);
        b.appendChild(make('span', 'sw')); b.onclick = function () { r[5](!r[3]); };
        row.appendChild(b);
      }
      $(r[0]).appendChild(row);
    });
  }

  let counting = null;
  function endCount() { clearInterval(counting); counting = null; $('count').hidden = true; }
  function afterTimer(then) {
    if (counting) return endCount(); // a second tap cancels
    if (!own.timer) return then();
    let n = own.timer; $('count').hidden = false; $('count').textContent = n;
    counting = setInterval(function () { if (--n) $('count').textContent = n; else { endCount(); if (!stopped) then(); } }, 1000);
  }

  let idle = null;
  function touched() {
    clearTimeout(idle);
    idle = setTimeout(function () {
      if (own.autoDim && !stopped && document.body.classList.contains('live') && document.body.dataset.page === 'Camera') $('dim').hidden = false; else touched();
    }, 60000);
  }
  document.addEventListener('touchstart', touched, { passive: true });

  $('start').onclick = begin;
  $('flip').onclick = function () { onCommand({ action: 'flip' }); };
  $('photo').onclick = function () { afterTimer(function () { takePhoto(pcInfo.photo === 'png'); }); };
  $('record').onclick = function () { if (state.recording) stopRecording(); else afterTimer(function () { startRecording(pcInfo.sound); }); };
  $('light').onclick = function () { onCommand({ action: 'set', torch: !state.torch }); };
  $('mic').onclick = function () { onCommand({ action: 'set', mic: !state.mic }); };
  $('hide').onclick = function () { if (hub) hub.send('viewers', { type: 'ask', what: 'hide', on: !pcInfo.hide }); };
  $('dimBtn').onclick = function () { $('dim').hidden = false; };
  $('dim').onclick = function () { $('dim').hidden = true; touched(); };
  $('leave').onclick = function () { shutdown('You disconnected. Your PC no longer gets the picture.'); };
  function drawStart() { Array.prototype.forEach.call($('startCam').children, function (b) { b.classList.toggle('on', b.dataset.v === state.facing); }); }
  $('startCam').onclick = function (e) { if (e.target.dataset.v) { state.facing = e.target.dataset.v; remember(); drawStart(); } };

  preview.addEventListener('resize', function () {
    if (!videoTrack) return;
    state.width = preview.videoWidth; state.height = preview.videoHeight;
    showMeta();
    pushState();
  });

  document.addEventListener('visibilitychange', function () {
    if (document.visibilityState !== 'visible' || stopped) return;
    keepAwake();
    if (videoTrack && videoTrack.readyState === 'ended') restartVideo(state.facing);
  });
  document.addEventListener('touchend', function () { if (!wake || wake.released) keepAwake(); }, { passive: true });

  paint(); drawStart();
  fetch(api('/api/pc')).then(function (r) { return r.json(); }).then(function (r) { if (r.name) { pcName = r.name; $('pcName').textContent = r.name; showLink(); } }).catch(function () {});
  if (own.started) begin(); // after the first time, go straight to the camera
})();
