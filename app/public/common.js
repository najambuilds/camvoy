/* Shared helpers for the laptop pages and the phone page. */
(function () {
  'use strict';
  const CB = (window.CB = {});

  CB.rand = function () {
    const a = new Uint8Array(6);
    (window.crypto || window.msCrypto).getRandomValues(a);
    return Array.from(a, (b) => b.toString(16).padStart(2, '0')).join('');
  };

  CB.withKey = function (url, key) {
    if (!key) return url;
    return url + (url.indexOf('?') >= 0 ? '&' : '?') + 'k=' + encodeURIComponent(key);
  };

  /* One event stream in, ordered posts out. */
  CB.hub = function (role, id, key, onMessage, onLink) {
    // Hold outgoing messages until the event stream is open (the hub knows us then).
    let opened;
    let chain = new Promise(function (resolve) { opened = resolve; });
    const es = new EventSource(CB.withKey('/api/events?role=' + role + '&id=' + id, key));
    es.onmessage = function (e) {
      let msg;
      try { msg = JSON.parse(e.data); } catch (_) { return; }
      onMessage(msg);
    };
    es.onopen = function () { opened(); if (onLink) onLink(true); };
    es.onerror = function () { if (onLink) onLink(false); };
    return {
      send: function (to, msg) {
        const body = JSON.stringify(Object.assign({}, msg, { to: to, from: id }));
        // Messages must arrive in the order they were sent.
        chain = chain.then(function () {
          return fetch(CB.withKey('/api/send', key), {
            method: 'POST', headers: { 'Content-Type': 'application/json' }, body: body,
          }).catch(function () {});
        });
        return chain;
      },
      close: function () { es.close(); },
    };
  };

  /* Best recording format this browser can write. Prefers plain MP4 (H.264). */
  CB.recordFormat = function (fromNetwork) {
    const can = function (m) { try { return MediaRecorder.isTypeSupported(m); } catch (_) { return false; } };
    // Safari (every iPhone browser) writes H.264 + AAC when asked for plain MP4.
    if (!fromNetwork && navigator.vendor && navigator.vendor.indexOf('Apple') === 0 && can('video/mp4')) return { mime: 'video/mp4', ext: 'mp4' };
    const list = [
      ['video/mp4;codecs="avc1.640028,mp4a.40.2"', 'mp4'],
      ['video/mp4;codecs="avc1.42E01E,mp4a.40.2"', 'mp4'],
      ['video/mp4;codecs="avc1.42E01E,opus"', 'mp4'],
      ['video/webm;codecs=vp9,opus', 'webm'],
      ['video/webm;codecs=vp8,opus', 'webm'],
      ['video/webm', 'webm'],
      ['video/mp4', 'mp4'],
    ];
    // A picture received over WiFi can change size while recording. WebM copes
    // with that; MP4 does not, so the laptop-side recorder prefers WebM.
    if (fromNetwork) list.sort(function (a, b) { return (a[1] === 'webm' ? 0 : 1) - (b[1] === 'webm' ? 0 : 1); });
    for (const f of list) if (can(f[0])) return { mime: f[0], ext: f[1] };
    return { mime: '', ext: 'webm' };
  };

  /* Size, rotate and mirror a video so it always fits its box. */
  CB.layout = function (video, box, settings) {
    const rot = (settings && settings.rotate) || 0;
    const mirror = !!(settings && settings.mirror);
    const bw = box.clientWidth, bh = box.clientHeight;
    const side = rot === 90 || rot === 270;
    video.style.position = 'absolute';
    video.style.left = '50%';
    video.style.top = '50%';
    video.style.width = (side ? bh : bw) + 'px';
    video.style.height = (side ? bw : bh) + 'px';
    video.style.objectFit = settings && settings.fill ? 'cover' : 'contain';
    video.style.objectPosition = side ? '50% 50%' : '50% 40%';
    video.style.transform = 'translate(-50%, -50%)' + (mirror ? ' scaleX(-1)' : '') + ' rotate(' + rot + 'deg)';
  };

  /*
   * Receives the phone's live video for the PC window. Calls back with status: 'waiting' | 'connecting' | 'live'.
   */
  CB.viewer = function (opts) {
    const id = 'v-' + CB.rand();
    let pc = null;
    let pendingIce = [];
    let stream = null;

    function status(s) { if (opts.onStatus) opts.onStatus(s); }

    function teardown() {
      if (pc) { try { pc.close(); } catch (_) {} }
      pc = null;
      pendingIce = [];
      stream = null;
      if (opts.video) opts.video.srcObject = null;
    }

    async function onOffer(msg) {
      teardown();
      status('connecting');
      const conn = (pc = new RTCPeerConnection({ iceServers: [] }));
      conn.ontrack = function (e) {
        // Ask the browser to show frames as soon as they arrive.
        try { e.receiver.jitterBufferTarget = 0; } catch (_) {}
        try { e.receiver.playoutDelayHint = 0; } catch (_) {}
        if (e.track.kind === 'video' && opts.onTrack) opts.onTrack(e.track);
        stream = e.streams[0] || stream || new MediaStream();
        if (!e.streams[0]) stream.addTrack(e.track);
        if (opts.video && opts.video.srcObject !== stream) {
          opts.video.srcObject = stream;
          const play = opts.video.play();
          if (play && play.catch) play.catch(function () {});
        }
      };
      conn.onicecandidate = function (e) {
        if (e.candidate) hub.send('cam', { type: 'ice', candidate: e.candidate });
      };
      conn.onconnectionstatechange = function () {
        if (conn !== pc) return;
        if (conn.connectionState === 'connected') status('live');
        else if (conn.connectionState === 'failed') {
          status('connecting');
          hub.send('cam', { type: 'cmd', action: 'reoffer' });
        }
      };
      try {
        // Let the phone turn the picture itself, so every copy arrives the right way up.
        const sdp = msg.sdp.sdp.replace(/^a=extmap:\d+(\/\w+)? urn:3gpp:video-orientation\r?\n/gm, '');
        await conn.setRemoteDescription({ type: 'offer', sdp: sdp });
        const queued = pendingIce; pendingIce = [];
        for (const c of queued) { try { await conn.addIceCandidate(c); } catch (_) {} }
        const answer = await conn.createAnswer();
        await conn.setLocalDescription(answer);
        hub.send('cam', { type: 'answer', sdp: conn.localDescription });
      } catch (err) {
        console.error('Could not connect to the phone', err);
        status('connecting');
      }
    }

    const hub = CB.hub('viewer', id, '', function (msg) {
      switch (msg.type) {
        case 'hello':
          if (opts.onHello) opts.onHello(msg);
          if (opts.onSettings) opts.onSettings(msg.settings);
          if (opts.onCamera && msg.camera) opts.onCamera(msg.camera);
          if (!pc) status(msg.cam ? 'connecting' : 'waiting');
          break;
        case 'cam-join': status('connecting'); break;
        case 'cam-leave': teardown(); status('waiting'); if (opts.onState) opts.onState(null); break;
        case 'offer': onOffer(msg); break;
        case 'ice':
          if (pc && pc.remoteDescription) pc.addIceCandidate(msg.candidate).catch(function () {});
          else pendingIce.push(msg.candidate);
          break;
        case 'state': if (opts.onState) opts.onState(msg.state); break;
        case 'settings': if (opts.onSettings) opts.onSettings(msg.settings); break;
        case 'camera': if (opts.onCamera) opts.onCamera(msg.camera); break;
        case 'cover': if (opts.onCover) opts.onCover(msg); break;
        case 'ask': if (opts.onAsk) opts.onAsk(msg); break;
        case 'capture': if (opts.onCapture) opts.onCapture(msg); break;
        case 'notice': if (opts.onNotice) opts.onNotice(msg); break;
      }
    });

    return {
      id: id,
      command: function (action, extra) {
        return hub.send('cam', Object.assign({ type: 'cmd', action: action }, extra || {}));
      },
      stream: function () { return stream; },
      stats: async function () {
        if (!pc) return null;
        const out = { width: 0, height: 0, fps: 0, rtt: null, buffer: null, codec: '' };
        let codecId = null;
        const report = await pc.getStats();
        const codecs = {};
        report.forEach(function (s) {
          if (s.type === 'inbound-rtp' && s.kind === 'video') {
            out.width = s.frameWidth || 0;
            out.height = s.frameHeight || 0;
            out.fps = Math.round(s.framesPerSecond || 0);
            codecId = s.codecId;
            if (s.jitterBufferEmittedCount) out.buffer = Math.round((s.jitterBufferDelay / s.jitterBufferEmittedCount) * 1000);
          } else if (s.type === 'candidate-pair' && s.nominated && s.state === 'succeeded' && s.currentRoundTripTime != null) {
            out.rtt = Math.round(s.currentRoundTripTime * 1000);
          } else if (s.type === 'codec') {
            codecs[s.id] = s.mimeType;
          }
        });
        if (codecId && codecs[codecId]) out.codec = codecs[codecId].replace('video/', '');
        return out;
      },
    };
  };
})();
