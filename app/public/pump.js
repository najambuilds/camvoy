/*
 * Background worker: hands finished pictures to the Camvoy webcam.
 * The graphics card turns, trims, resizes and adjusts each picture and packs it exactly as the
 * call app wants it, so only a small, ready picture has to be copied. If the graphics card cannot
 * do it, the raw picture is sent and the app does the same work itself.
 */
'use strict';
let active = false, failed = 0, run = 0, count = 0, flying = 0;
let view = { mirror: false, rotate: 0, fill: false, sharpen: false, bright: 0, contrast: 0, colour: 0, warm: 0 };
let W = 1280, H = 720;
let sent = 0, got = 0, copyMs = 0, postMs = 0, format = '', plain = false;
let gpu = null, gpuFails = 0;
let way = 'gpu', slow = 0, trial = null; // if the graphics card way is slow on this PC, try the other one and keep the quicker
const LIMIT = 4; // pictures that may be on their way at once

self.onmessage = function (e) {
  const d = e.data;
  if (d.view) view = Object.assign({}, view, d.view);
  if (d.size && d.size[0] % 4 === 0 && d.size[1] % 4 === 0) { W = d.size[0]; H = d.size[1]; }
  if (d.active != null) active = d.active;
  if (d.way) { way = d.way; slow = -1e9; trial = null; } // for tests
  if (d.readable) read(d.readable, ++run);
};
setInterval(function () {
  if (active && got >= 15) {
    if (trial) {
      if (++trial.n > 2) trial.sum += sent; // the first two seconds do not count
      if (trial.n === 8) {
        if (trial.sum / 6 < trial.before * 1.15) way = 'gpu';
        postMessage({ error: 'way: ' + way + ', graphics card ' + trial.before + ', other ' + Math.round(trial.sum / 6) });
        trial = null; slow = -1e9; // decided for this session
      }
    } else if (way === 'gpu' && gpuFails < 3) {
      slow = sent < got * 0.7 ? slow + 1 : Math.min(slow, 0);
      if (slow >= 6) { trial = { n: 0, sum: 0, before: sent }; way = 'raw'; }
    }
  }
  postMessage({ fps: sent, got: got, format: format, way: gpuFails < 3 ? way : 'raw', copyMs: sent ? Math.round(copyMs / sent) : 0, postMs: sent ? Math.round(postMs / sent) : 0 });
  sent = got = copyMs = postMs = 0;
}, 1000);

function problem(err) { if (failed++ < 20) postMessage({ error: String(err) }); }

async function read(readable, mine) {
  const reader = readable.getReader();
  for (;;) {
    let r;
    try { r = await reader.read(); } catch (err) { if (mine === run) postMessage({ error: 'read ' + err }); return; }
    if (r.done) { if (mine === run) postMessage({ error: 'video ended' }); return; }
    if (mine !== run) { r.value.close(); reader.cancel().catch(function () {}); return; }
    got++;
    // Always the newest picture: skip one rather than queue it.
    if (!active || flying >= LIMIT) { r.value.close(); continue; }
    flying++;
    send(r.value).catch(problem).then(function () { flying--; });
  }
}

async function send(frame) {
  const n = ++count, t0 = performance.now();
  let made = null;
  format = String(frame.format);
  if (gpuFails < 3 && way === 'gpu') {
    try { made = await onGpu(frame); }
    catch (err) { problem('gpu ' + err); gpu = null; gpuFails++; }
  }
  if (!made) made = await raw(frame);
  frame.close();
  const t1 = performance.now();
  const stop = new AbortController(), timer = setTimeout(function () { stop.abort(); }, 2000);
  try {
    const res = await fetch('/api/frame?n=' + n + made.query, { method: 'POST', body: plain ? made.data : new Blob([made.data]), signal: stop.signal })
      .catch(function (err) { plain = !plain; throw err; });
    if (!res.ok) throw new Error('webcam ' + res.status + made.query);
    sent++; copyMs += t1 - t0; postMs += performance.now() - t1;
  } finally { clearTimeout(timer); }
}

async function raw(frame) {
  let kind = frame.format, options;
  if (kind !== 'I420' && kind !== 'NV12') { kind = 'RGBA'; options = { format: 'RGBA' }; }
  const data = new ArrayBuffer(frame.allocationSize(options));
  const layout = await frame.copyTo(data, options), box = frame.visibleRect;
  const full = kind !== 'RGBA' && frame.colorSpace && frame.colorSpace.fullRange ? 1 : 0;
  return { data: data, query: '&f=' + kind + '&w=' + box.width + '&h=' + box.height + '&full=' + full + '&l=' + layout.map(function (p) { return p.offset + ',' + p.stride; }).join(',') };
}

/* ---------------------------------------------------- on the graphics card */

const VERT = '#version 300 es\nvoid main(){vec2 p=vec2((gl_VertexID<<1)&2,gl_VertexID&2);gl_Position=vec4(p*2.-1.,0,1);}';

// Step 1: the call picture in ordinary colours. Row 0 is the top row everywhere.
const SCENE = `#version 300 es
precision highp float;
uniform sampler2D src; uniform vec2 out_, dst; uniform vec4 crop; uniform int rot, taps; uniform bool mirror;
uniform float gam, con, sat, warm;
out vec4 o;
vec2 back(vec2 p){
  if(mirror) p.x=1.-p.x;
  if(rot==90) return vec2(p.y,1.-p.x);
  if(rot==180) return 1.-p;
  if(rot==270) return vec2(1.-p.y,p.x);
  return p;
}
void main(){
  vec2 p=gl_FragCoord.xy, lo=floor((out_-dst)*.5+.5);
  if(p.x<lo.x||p.y<lo.y||p.x>lo.x+dst.x||p.y>lo.y+dst.y){o=vec4(0,0,0,1);return;}
  vec3 c=vec3(0);
  for(int j=0;j<taps;j++)for(int i=0;i<taps;i++){
    vec2 q=(p-lo-.5+(vec2(i,j)+.5)/float(taps))/dst;
    c+=textureLod(src,back(crop.xy+q*crop.zw),0.).rgb;
  }
  c/=float(taps*taps);
  c=(pow(c,vec3(gam))-.5)*con+.5;
  c=mix(vec3(dot(c,vec3(.2126,.7152,.0722))),c,sat)+warm*vec3(.105,-.019,-.124);
  o=vec4(clamp(c,0.,1.),1);
}`;

// Step 2: pack as NV12 (BT.709, video range), four bytes in each output pixel.
const PACK = `#version 300 es
precision highp float;
uniform sampler2D src; uniform ivec2 size; uniform bool sharp;
out vec4 o;
const vec3 K=vec3(.2126,.7152,.0722);
vec3 px(int x,int y){return texelFetch(src,clamp(ivec2(x,y),ivec2(0),size-1),0).rgb;}
float l(int x,int y){return dot(px(x,y),K);}
float Y(int x,int y){
  float c=l(x,y);
  if(sharp){
    float b=(4.*c+2.*(l(x-1,y)+l(x+1,y)+l(x,y-1)+l(x,y+1))+l(x-1,y-1)+l(x+1,y-1)+l(x-1,y+1)+l(x+1,y+1))/16., e=c-b;
    if(abs(e)>.0125) c=clamp(c+e*.75,0.,1.);
  }
  return (16.+219.*c)/255.;
}
vec2 UV(int x,int y){
  vec3 c=(px(x,y)+px(x+1,y)+px(x,y+1)+px(x+1,y+1))*.25; float y0=dot(c,K);
  return (128.+224.*vec2((c.b-y0)/1.8556,(c.r-y0)/1.5748))/255.;
}
void main(){
  ivec2 p=ivec2(gl_FragCoord.xy); int x=p.x*4;
  if(p.y<size.y) o=vec4(Y(x,p.y),Y(x+1,p.y),Y(x+2,p.y),Y(x+3,p.y));
  else { int y=(p.y-size.y)*2; o=vec4(UV(x,y),UV(x+2,y)); }
}`;

function makeGpu() {
  const gl = new OffscreenCanvas(16, 16).getContext('webgl2', { alpha: false, antialias: false, depth: false, powerPreference: 'high-performance' });
  if (!gl) throw new Error('no webgl2');
  const program = function (frag) {
    const p = gl.createProgram();
    [[gl.VERTEX_SHADER, VERT], [gl.FRAGMENT_SHADER, frag]].forEach(function (s) {
      const sh = gl.createShader(s[0]); gl.shaderSource(sh, s[1]); gl.compileShader(sh); gl.attachShader(p, sh);
    });
    gl.linkProgram(p);
    if (!gl.getProgramParameter(p, gl.LINK_STATUS)) throw new Error('shader ' + gl.getProgramInfoLog(p) + gl.getShaderInfoLog(gl.getAttachedShaders(p)[1]));
    const u = {};
    for (let i = gl.getProgramParameter(p, gl.ACTIVE_UNIFORMS) - 1; i >= 0; i--) { const name = gl.getActiveUniform(p, i).name; u[name] = gl.getUniformLocation(p, name); }
    return { p: p, u: u };
  };
  const texture = function (filter) {
    const t = gl.createTexture(); gl.bindTexture(gl.TEXTURE_2D, t);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, filter); gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAG_FILTER, filter);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_S, gl.CLAMP_TO_EDGE); gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_T, gl.CLAMP_TO_EDGE);
    return t;
  };
  const g = { gl: gl, scene: program(SCENE), pack: program(PACK), src: texture(gl.LINEAR), mid: texture(gl.NEAREST), out: texture(gl.NEAREST),
    midBox: gl.createFramebuffer(), outBox: gl.createFramebuffer(), w: 0, h: 0, spare: [] };
  gl.bindVertexArray(gl.createVertexArray());
  gl.pixelStorei(gl.PACK_ALIGNMENT, 4);
  return g;
}

function resizeGpu(g, w, h) {
  const gl = g.gl;
  [[g.mid, g.midBox, w, h], [g.out, g.outBox, w / 4, h * 3 / 2]].forEach(function (x) {
    gl.bindTexture(gl.TEXTURE_2D, x[0]);
    gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA8, x[2], x[3], 0, gl.RGBA, gl.UNSIGNED_BYTE, null);
    gl.bindFramebuffer(gl.FRAMEBUFFER, x[1]);
    gl.framebufferTexture2D(gl.FRAMEBUFFER, gl.COLOR_ATTACHMENT0, gl.TEXTURE_2D, x[0], 0);
  });
  g.w = w; g.h = h; g.spare = [];
}

async function onGpu(frame) {
  const g = gpu || (gpu = makeGpu()), gl = g.gl, w = W, h = H;
  if (gl.isContextLost()) throw new Error('graphics card reset');
  if (g.w !== w || g.h !== h) resizeGpu(g, w, h);

  gl.activeTexture(gl.TEXTURE0);
  gl.bindTexture(gl.TEXTURE_2D, g.src);
  gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA, gl.RGBA, gl.UNSIGNED_BYTE, frame);

  // Where the picture goes: the same rules as render() in frames.go.
  const side = view.rotate === 90 || view.rotate === 270;
  const sw = side ? frame.displayHeight : frame.displayWidth, sh = side ? frame.displayWidth : frame.displayHeight;
  const crop = [0, 0, 1, 1], dst = [w, h], wide = sw / sh, want = w / h;
  if (view.fill || Math.abs(wide - want) < 0.02) {
    if (wide > want) { crop[2] = want / wide; crop[0] = (1 - crop[2]) / 2; }
    else { crop[3] = wide / want; crop[1] = (1 - crop[3]) * 0.4; } // a bit above the middle, where faces are
  } else if (wide > want) dst[1] = Math.round(w / wide / 2) * 2;
  else dst[0] = Math.round(h * wide / 2) * 2;

  let u = g.scene.u;
  gl.useProgram(g.scene.p);
  gl.bindFramebuffer(gl.FRAMEBUFFER, g.midBox);
  gl.viewport(0, 0, w, h);
  gl.uniform2f(u.out_, w, h); gl.uniform2f(u.dst, dst[0], dst[1]); gl.uniform4f(u.crop, crop[0], crop[1], crop[2], crop[3]);
  gl.uniform1i(u.rot, view.rotate); gl.uniform1i(u.mirror, view.mirror ? 1 : 0);
  gl.uniform1i(u.taps, Math.max(1, Math.min(6, Math.ceil(sw * crop[2] / dst[0] - 0.05))));
  gl.uniform1f(u.gam, Math.pow(2, -view.bright / 50)); gl.uniform1f(u.con, Math.pow(2, view.contrast / 50));
  gl.uniform1f(u.sat, 1 + view.colour / 50); gl.uniform1f(u.warm, view.warm / 50);
  gl.drawArrays(gl.TRIANGLES, 0, 3);

  u = g.pack.u;
  gl.useProgram(g.pack.p);
  gl.bindTexture(gl.TEXTURE_2D, g.mid);
  gl.bindFramebuffer(gl.FRAMEBUFFER, g.outBox);
  gl.viewport(0, 0, w / 4, h * 3 / 2);
  gl.uniform2i(u.size, w, h); gl.uniform1i(u.sharp, view.sharpen ? 1 : 0);
  gl.drawArrays(gl.TRIANGLES, 0, 3);

  const bytes = w * h * 3 / 2, box = g.spare.pop() || gl.createBuffer();
  gl.bindBuffer(gl.PIXEL_PACK_BUFFER, box);
  gl.bufferData(gl.PIXEL_PACK_BUFFER, bytes, gl.STREAM_READ);
  gl.readPixels(0, 0, w / 4, h * 3 / 2, gl.RGBA, gl.UNSIGNED_BYTE, 0);
  gl.bindBuffer(gl.PIXEL_PACK_BUFFER, null);
  const fence = gl.fenceSync(gl.SYNC_GPU_COMMANDS_COMPLETE, 0);
  gl.flush();
  const t = performance.now();
  for (;;) { // let the card finish without holding anything up
    const s = gl.clientWaitSync(fence, 0, 0);
    if (s === gl.ALREADY_SIGNALED || s === gl.CONDITION_SATISFIED) break;
    if (s === gl.WAIT_FAILED || performance.now() - t > 1000) throw new Error('graphics card too slow');
    await new Promise(function (r) { setTimeout(r, 1); });
  }
  gl.deleteSync(fence);
  const data = new Uint8Array(bytes);
  gl.bindBuffer(gl.PIXEL_PACK_BUFFER, box);
  gl.getBufferSubData(gl.PIXEL_PACK_BUFFER, 0, data);
  gl.bindBuffer(gl.PIXEL_PACK_BUFFER, null);
  if (g.w === w && g.h === h) g.spare.push(box); else gl.deleteBuffer(box);
  if (!count || count % 300 === 0) { const e = gl.getError(); if (e) throw new Error('gl ' + e); }
  return { data: data, query: '&f=READY&w=' + w + '&h=' + h + '&l=0,' + w };
}
