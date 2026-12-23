package main

import (
	"math/rand"
	"testing"
)

func pattern(w, h int) *Frame {
	f := newFrame(w, h)
	for i := range f.Y {
		f.Y[i] = byte(16 + (i%w)*200/w)
	}
	for i := range f.UV {
		f.UV[i] = byte(100 + i%2*50)
	}
	return f
}
func TestOrientMatchesPreview(t *testing.T) {
	// a 4x2 picture: a b c d / e f g h
	f := &Frame{W: 4, H: 2, Y: []byte("abcdefgh"), UV: []byte{1, 2, 3, 4}}
	for _, c := range []struct {
		v View
		s string
	}{
		{View{}, "abcdefgh"}, {View{Mirror: true}, "dcbahgfe"}, {View{Rotate: 180}, "hgfedcba"},
		{View{Rotate: 90}, "eafbgchd"}, {View{Rotate: 270}, "dhcgbfae"},
		{View{Mirror: true, Rotate: 90}, "aebfcgdh"}, {View{Mirror: true, Rotate: 270}, "hdgcfbea"}, {View{Mirror: true, Rotate: 180}, "efghabcd"},
	} {
		if got := string(orient(f, c.v).Y); got != c.s {
			t.Errorf("%+v: got %s want %s", c.v, got, c.s)
		}
	}
}
func TestRenderAllShapes(t *testing.T) {
	for _, src := range [][2]int{{1920, 1080}, {1080, 1920}, {1280, 720}, {640, 480}, {3840, 2160}, {480, 270}, {1918, 1078}} {
		for _, dst := range [][2]int{{1920, 1080}, {1280, 720}, {960, 540}, {640, 360}} {
			for _, rot := range []int{0, 90, 180, 270} {
				for _, fill := range []bool{false, true} {
					out := make([]byte, dst[0]*dst[1]*3/2)
					render(pattern(src[0], src[1]), View{Rotate: rot, Fill: fill, Sharpen: rot == 90, Mirror: rot == 180}, dst[0], dst[1], out)
					mid := out[dst[0]*(dst[1]/2)+dst[0]/2]
					if mid < 90 || mid > 140 {
						t.Errorf("%v->%v rot %d fill %v: middle %d", src, dst, rot, fill, mid)
					}
					if u, v := out[dst[0]*dst[1]*5/4+dst[0]/2], out[dst[0]*dst[1]*5/4+dst[0]/2+1]; u != 100 || v != 150 {
						t.Errorf("%v->%v rot %d: colour %d %d", src, dst, rot, u, v)
					}
				}
			}
		}
	}
}
func TestDecodeRejectsBadInput(t *testing.T) {
	r := rand.New(rand.NewSource(1))
	for i := 0; i < 20000; i++ {
		buf := make([]byte, r.Intn(5000))
		pl := []plane{{r.Intn(6000) - 500, r.Intn(400) - 50}, {r.Intn(6000) - 500, r.Intn(400) - 50}, {r.Intn(6000) - 500, r.Intn(400) - 50}}
		decodeFrame(buf, []string{"I420", "NV12", "RGBA", "x"}[r.Intn(4)], r.Intn(80)-5, r.Intn(80)-5, pl[:r.Intn(4)], i%2 == 0) // must not panic
	}
}
func BenchmarkSameSize(b *testing.B) { bench(b, View{}, 1920, 1080) }
func Benchmark720(b *testing.B)      { bench(b, View{}, 1280, 720) }
func BenchmarkWorst(b *testing.B) {
	bench(b, View{Mirror: true, Rotate: 90, Sharpen: true}, 1920, 1080)
}
func bench(b *testing.B, v View, w, h int) {
	f, out := pattern(1920, 1080), make([]byte, w*h*3/2)
	for b.Loop() {
		render(f, v, w, h, out)
	}
}
