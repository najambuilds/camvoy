package main

import (
	"errors"
	"image"
	"math"
	"runtime"
	"sync"
	"time"
)

// Frame is one picture in NV12 (all brightness bytes, then colour pairs), limited range.
type Frame struct {
	Ready bool // already turned, trimmed and adjusted for the call
	W, H  int
	Y, UV []byte
}

func newFrame(w, h int) *Frame {
	return &Frame{W: w, H: h, Y: make([]byte, w*h), UV: make([]byte, w*h/2)}
}

// Feed holds the newest picture. Readers wait for a newer one.
type Feed struct {
	mu   sync.Mutex
	cond *sync.Cond
	cur  *Frame
	seq  uint64
	at   time.Time
}

func newFeed() *Feed { f := &Feed{}; f.cond = sync.NewCond(&f.mu); return f }

func (f *Feed) Publish(fr *Frame) {
	f.mu.Lock()
	f.cur, f.at = fr, time.Now()
	f.seq++
	f.mu.Unlock()
	f.cond.Broadcast()
}

// Latest is the newest picture, if there is one.
func (f *Feed) Latest() *Frame {
	f.mu.Lock()
	defer f.mu.Unlock()
	return f.cur
}

// Next waits up to about a quarter second for a picture newer than seq.
func (f *Feed) Next(seq uint64) (*Frame, uint64) {
	f.mu.Lock()
	defer f.mu.Unlock()
	if f.seq == seq {
		t := time.AfterFunc(250*time.Millisecond, f.cond.Broadcast)
		f.cond.Wait()
		t.Stop()
	}
	if f.seq == seq {
		return nil, seq
	}
	return f.cur, f.seq
}

// parallel splits n rows over the CPU cores.
func parallel(n int, fn func(from, to int)) {
	k := runtime.GOMAXPROCS(0)
	if k > 4 {
		k = 4
	}
	if k <= 1 || n < 64 {
		fn(0, n)
		return
	}
	var wg sync.WaitGroup
	for i := 0; i < k; i++ {
		a, b := n*i/k, n*(i+1)/k
		wg.Add(1)
		go func() { defer wg.Done(); fn(a, b) }()
	}
	wg.Wait()
}

type plane struct{ off, stride int }

var errFrame = errors.New("bad picture")

var fullToLimitedY, fullToLimitedC [256]byte

func init() {
	for i := range 256 {
		fullToLimitedY[i] = byte(16 + (i*219+127)/255)
		c := (i-128)*224/255 + 128
		fullToLimitedC[i] = byte(c)
	}
}

// decodeFrame turns the browser's raw picture into a Frame. Every size is checked first.
func decodeFrame(buf []byte, format string, w, h int, p []plane, full bool) (*Frame, error) {
	if w < 16 || h < 16 || w > 4096 || h > 4096 {
		return nil, errFrame
	}
	fits := func(pl plane, rowBytes, rows int) bool {
		return pl.off >= 0 && pl.stride >= rowBytes && pl.stride <= 1<<16 && pl.off+pl.stride*(rows-1)+rowBytes <= len(buf)
	}
	ew, eh := w&^1, h&^1
	fr := newFrame(ew, eh)
	switch format {
	case "READY": // the app window made the finished call picture on the graphics card
		if w != ew || h != eh || len(buf) != w*h*3/2 {
			return nil, errFrame
		}
		copy(fr.Y, buf[:w*h])
		copy(fr.UV, buf[w*h:])
		fr.Ready = true
	case "I420", "NV12":
		need := 3
		if format == "NV12" {
			need = 2
		}
		cw, ch := (w+1)/2, (h+1)/2
		if len(p) < need || !fits(p[0], w, h) {
			return nil, errFrame
		}
		if format == "NV12" && !fits(p[1], cw*2, ch) || format == "I420" && (!fits(p[1], cw, ch) || !fits(p[2], cw, ch)) {
			return nil, errFrame
		}
		parallel(eh, func(a, b int) {
			for y := a; y < b; y++ {
				s := buf[p[0].off+y*p[0].stride:][:ew]
				d := fr.Y[y*ew:][:ew]
				if full {
					for x, v := range s {
						d[x] = fullToLimitedY[v]
					}
				} else {
					copy(d, s)
				}
			}
		})
		for y := 0; y < eh/2; y++ {
			d := fr.UV[y*ew:][:ew]
			if format == "NV12" {
				copy(d, buf[p[1].off+y*p[1].stride:][:ew])
			} else {
				u := buf[p[1].off+y*p[1].stride:][:ew/2]
				v := buf[p[2].off+y*p[2].stride:][:ew/2]
				for x := range u {
					d[2*x], d[2*x+1] = u[x], v[x]
				}
			}
			if full {
				for x, v := range d {
					d[x] = fullToLimitedC[v]
				}
			}
		}
	case "RGBA":
		if len(p) < 1 || !fits(p[0], w*4, h) {
			return nil, errFrame
		}
		parallel(eh/2, func(a, b int) {
			for by := a; by < b; by++ {
				for y := by * 2; y < by*2+2; y++ {
					s := buf[p[0].off+y*p[0].stride:]
					for x := 0; x < ew; x++ {
						r, g, bl := int(s[x*4]), int(s[x*4+1]), int(s[x*4+2])
						fr.Y[y*ew+x] = byte((47*r+157*g+16*bl+128)>>8 + 16)
					}
				}
				s := buf[p[0].off+by*2*p[0].stride:]
				for x := 0; x < ew; x += 2 {
					r, g, bl := (int(s[x*4])+int(s[x*4+4]))/2, (int(s[x*4+1])+int(s[x*4+5]))/2, (int(s[x*4+2])+int(s[x*4+6]))/2
					fr.UV[by*ew+x] = byte((-26*r-86*g+112*bl+128)>>8 + 128)
					fr.UV[by*ew+x+1] = byte((112*r-102*g-10*bl+128)>>8 + 128)
				}
			}
		})
	default:
		return nil, errFrame
	}
	return fr, nil
}

// View is how the picture should look in the call.
type View struct {
	Mirror  bool `json:"mirror"`
	Rotate  int  `json:"rotate"`
	Fill    bool `json:"fill"`
	Sharpen bool `json:"sharpen"`
	// -50 to 50, 0 = as the phone sends it
	Bright   int `json:"bright"`
	Contrast int `json:"contrast"`
	Colour   int `json:"colour"`
	Warm     int `json:"warm"`
}

func (v View) valid() bool {
	in := func(n int) bool { return n >= -50 && n <= 50 }
	return v.Rotate%90 == 0 && v.Rotate >= 0 && v.Rotate < 360 && in(v.Bright) && in(v.Contrast) && in(v.Colour) && in(v.Warm)
}

// adjust applies the picture sliders. The graphics card normally does this; it is here for PCs where that fails.
func adjust(Y, UV []byte, v View) {
	if v.Bright == 0 && v.Contrast == 0 && v.Colour == 0 && v.Warm == 0 {
		return
	}
	gamma, con := math.Exp2(-float64(v.Bright)/50), math.Exp2(float64(v.Contrast)/50)
	col := 1 + float64(v.Colour)/50
	var ly, lu, lv [256]byte
	c8 := func(x, lo, hi float64) byte { return byte(max(lo, min(hi, x+0.5))) }
	for i := range 256 {
		y := max(0, min(1, (float64(i)-16)/219))
		ly[i] = c8(16+219*((math.Pow(y, gamma)-0.5)*con+0.5), 16, 235)
		lu[i] = c8(128+(float64(i)-128)*col*con-float64(v.Warm)*0.3, 16, 240)
		lv[i] = c8(128+(float64(i)-128)*col*con+float64(v.Warm)*0.3, 16, 240)
	}
	for i, y := range Y {
		Y[i] = ly[y]
	}
	for i := 0; i+1 < len(UV); i += 2 {
		UV[i], UV[i+1] = lu[UV[i]], lv[UV[i+1]]
	}
}

// orient mirrors first, then turns clockwise, the same order as the preview.
func orient(f *Frame, v View) *Frame {
	if !v.Mirror && v.Rotate == 0 {
		return f
	}
	if v.Mirror && v.Rotate%180 == 90 {
		v.Rotate = 360 - v.Rotate // the finished picture is flipped left to right, not the phone's own
	}
	ow, oh := f.W, f.H
	if v.Rotate == 90 || v.Rotate == 270 {
		ow, oh = oh, ow
	}
	o := newFrame(ow, oh)
	turn := func(dst, src []byte, sw, sh, dw, dh, n int) {
		// source position = base + x*dx + y*dy, in samples
		var base, dx, dy int
		switch v.Rotate {
		case 0:
			base, dx, dy = 0, 1, sw
		case 90:
			base, dx, dy = (sh-1)*sw, -sw, 1
		case 180:
			base, dx, dy = (sh-1)*sw+sw-1, -1, -sw
		case 270:
			base, dx, dy = sw-1, sw, -1
		}
		if v.Mirror { // reflect the source left to right
			switch v.Rotate {
			case 0:
				base, dx = sw-1, -1
			case 90:
				base, dy = (sh-1)*sw+sw-1, -1
			case 180:
				base, dx = (sh-1)*sw, 1
			case 270:
				base, dy = 0, 1
			}
		}
		parallel(dh, func(a, b int) {
			for y := a; y < b; y++ {
				s, d := base+y*dy, dst[y*dw*n:][:dw*n]
				if n == 1 {
					for x := range d {
						d[x] = src[s]
						s += dx
					}
				} else {
					for x := 0; x < len(d); x += 2 {
						d[x], d[x+1] = src[2*s], src[2*s+1]
						s += dx
					}
				}
			}
		})
	}
	turn(o.Y, f.Y, f.W, f.H, ow, oh, 1)
	turn(o.UV, f.UV, f.W/2, f.H/2, ow/2, oh/2, 2)
	return o
}

type tap struct {
	first int
	w     []int32
}

// taps builds resize weights: averaging when shrinking (keeps detail clean), blending when growing.
func taps(dst, src int, from, size float64) []tap {
	out := make([]tap, dst)
	r := size / float64(dst)
	for i := range out {
		var lo, hi float64
		if r >= 1 {
			lo, hi = from+float64(i)*r, from+float64(i+1)*r
		} else {
			c := from + (float64(i)+0.5)*r
			lo, hi = c-0.5, c+0.5
		}
		a, b := int(floor(lo)), int(ceil(hi))
		var ws []float64
		var sum float64
		first := -1
		for j := a; j < b; j++ {
			cover := min(hi, float64(j+1)) - max(lo, float64(j))
			if cover <= 1e-9 {
				continue
			}
			k := min(max(j, 0), src-1)
			if first < 0 {
				first = k
			}
			for len(ws) <= k-first {
				ws = append(ws, 0)
			}
			ws[k-first] += cover
			sum += cover
		}
		t := tap{first: first, w: make([]int32, len(ws))}
		var total int32
		big := 0
		for j, w := range ws {
			t.w[j] = int32(w/sum*16384 + 0.5)
			total += t.w[j]
			if t.w[j] > t.w[big] {
				big = j
			}
		}
		t.w[big] += 16384 - total
		out[i] = t
	}
	return out
}

func floor(v float64) float64 {
	i := float64(int(v))
	if i > v {
		i--
	}
	return i
}
func ceil(v float64) float64 { return -floor(-v) }

type box struct{ x, y, w, h float64 }

// resize scales the part of src inside crop into dst (dw x dh at dx,dy of a wider picture).
func resize(dst []byte, dstStride, dx, dy, dw, dh int, src []byte, sw, sh, n int, crop box) {
	hx, vy := taps(dw, sw, crop.x, crop.w), taps(dh, sh, crop.y, crop.h)
	y0 := vy[0].first
	last := vy[dh-1]
	rows := last.first + len(last.w) - y0
	tmp := make([]uint16, rows*dw*n)
	parallel(rows, func(a, b int) {
		for r := a; r < b; r++ {
			s := src[(y0+r)*sw*n:][:sw*n]
			d := tmp[r*dw*n:][:dw*n]
			for x, t := range hx {
				for c := 0; c < n; c++ {
					var v int32
					o := t.first*n + c
					for _, w := range t.w {
						v += w * int32(s[o])
						o += n
					}
					d[x*n+c] = uint16(v >> 8)
				}
			}
		}
	})
	parallel(dh, func(a, b int) {
		acc := make([]int32, dw*n)
		for y := a; y < b; y++ {
			t := vy[y]
			clear(acc)
			for i, w := range t.w {
				s := tmp[(t.first-y0+i)*dw*n:][:dw*n]
				for x, v := range s {
					acc[x] += w * int32(v)
				}
			}
			d := dst[(dy+y)*dstStride+dx*n:][:dw*n]
			for x, v := range acc {
				d[x] = byte(min((v+1<<19)>>20, 255))
			}
		}
	})
}

// sharpenLuma adds a mild edge boost, for calls that soften the picture.
func sharpenLuma(p []byte, w, h int) {
	src := append([]byte(nil), p...)
	parallel(h-2, func(a, b int) {
		for y := a + 1; y < b+1; y++ {
			u, m, l, d := src[(y-1)*w:][:w], src[y*w:][:w], src[(y+1)*w:][:w], p[y*w:][:w]
			for x := 1; x < w-1; x++ {
				c := int(m[x])
				blur := (4*c + 2*(int(u[x])+int(l[x])+int(m[x-1])+int(m[x+1])) + int(u[x-1]) + int(u[x+1]) + int(l[x-1]) + int(l[x+1]) + 8) >> 4
				e := c - blur
				if e > -3 && e < 3 {
					continue // leave noise alone
				}
				d[x] = byte(min(max(c+e*3/4, 16), 235))
			}
		}
	})
}

// render makes the exact picture the call app asked for, in NV12.
func render(f *Frame, v View, w, h int, out []byte) {
	if f.Ready {
		v = View{}
	}
	o := orient(f, v)
	Y, UV := out[:w*h], out[w*h:w*h*3/2]
	if o.W == w && o.H == h {
		copy(Y, o.Y)
		copy(UV, o.UV)
	} else {
		sw, sh := float64(o.W), float64(o.H)
		crop := box{0, 0, sw, sh}
		dw, dh := w, h
		if v.Fill || abs(sw/sh-float64(w)/float64(h)) < 0.02 {
			if sw*float64(h) > sh*float64(w) { // too wide: trim the sides
				crop.w = sh * float64(w) / float64(h)
				crop.x = (sw - crop.w) / 2
			} else { // too tall: trim top and bottom, keep faces (a bit above the middle)
				crop.h = sw * float64(h) / float64(w)
				crop.y = (sh - crop.h) * 0.4
			}
		} else {
			if sw*float64(h) > sh*float64(w) {
				dh = int(sh*float64(w)/sw+0.5) &^ 1
			} else {
				dw = int(sw*float64(h)/sh+0.5) &^ 1
			}
			for i := range Y {
				Y[i] = 16
			}
			for i := range UV {
				UV[i] = 128
			}
		}
		dx, dy := (w-dw)/2&^1, (h-dh)/2&^1
		resize(Y, w, dx, dy, dw, dh, o.Y, o.W, o.H, 1, crop)
		half := box{crop.x / 2, crop.y / 2, crop.w / 2, crop.h / 2}
		resize(UV, w, dx/2, dy/2, dw/2, dh/2, o.UV, o.W/2, o.H/2, 2, half)
	}
	if v.Sharpen {
		sharpenLuma(Y, w, h)
	}
	adjust(Y, UV, v)
}

func abs(v float64) float64 {
	if v < 0 {
		return -v
	}
	return v
}

// testPicture draws moving colour bars, so the webcam can be checked without a phone.
func testPicture(n int) *Frame {
	const w, h = 1920, 1080
	bars := [8][3]byte{{180, 128, 128}, {168, 44, 136}, {145, 147, 44}, {133, 63, 52}, {63, 193, 204}, {51, 109, 212}, {28, 212, 120}, {32, 128, 128}}
	f := newFrame(w, h)
	f.Ready = true
	for x := range w {
		f.Y[x] = bars[x*8/w][0]
		if x%2 == 0 {
			f.UV[x], f.UV[x+1] = bars[x*8/w][1], bars[x*8/w][2]
		}
	}
	for y := 1; y < h; y++ {
		copy(f.Y[y*w:], f.Y[:w])
	}
	for y := 1; y < h/2; y++ {
		copy(f.UV[y*w:], f.UV[:w])
	}
	bx := (n * 12) % (w - 200)
	for y := 760; y < 960; y++ { // moving white block with fine lines: shows smoothness and sharpness
		for x := bx; x < bx+200; x++ {
			v := byte(235)
			if y > 860 && x%4 < 2 {
				v = 16
			}
			f.Y[y*w+x] = v
		}
	}
	for y := 380; y < 480; y++ {
		for x := (bx &^ 1); x < (bx&^1)+200; x++ {
			f.UV[y*w+x] = 128
		}
	}
	return f
}

// nv12Image turns a webcam picture (BT.709, video range) into an ordinary one.
func nv12Image(p []byte, w, h int) *image.RGBA {
	im := image.NewRGBA(image.Rect(0, 0, w, h))
	c8 := func(v float64) byte { return byte(max(0, min(255, v+0.5))) }
	for y := 0; y < h; y++ {
		for x := 0; x < w; x++ {
			l := 1.164384 * (float64(p[y*w+x]) - 16)
			i := w*h + y/2*w + x/2*2
			u, v := float64(p[i])-128, float64(p[i+1])-128
			o := im.Pix[y*im.Stride+x*4:]
			o[0], o[1], o[2], o[3] = c8(l+1.792741*v), c8(l-0.213249*u-0.532909*v), c8(l+2.112402*u), 255
		}
	}
	return im
}
