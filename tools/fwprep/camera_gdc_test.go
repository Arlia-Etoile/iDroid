// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"fmt"
	"reflect"
	"testing"

	"github.com/blacktop/go-plist"
)

// All profile data here is synthetic: no firmware fixture or calibration data.
func TestCameraBridgeGeometricCorrection(t *testing.T) {
	cases := []struct {
		name, front                  string
		profileUltra, inventoryUltra bool
	}{
		{"D27", "Front Camera", true, true},
		{"D27-unlisted-ultra", "Front Camera", true, false},
		{"D27-missing-ultra", "Front Camera", false, true},
		{"J310", padFrontCamera, false, false},
	}
	for _, tc := range cases {
		for _, correction := range []any{true, false, nil} {
			for _, expands := range []any{true, false, nil} {
				for _, fps := range []int{30, 60} {
					t.Run(fmt.Sprintf("%s/gdc=%v/expands=%v/%dfps", tc.name, correction, expands, fps), func(t *testing.T) {
						equal := func(label string, got, want any) {
							t.Helper()
							if !reflect.DeepEqual(got, want) {
								t.Fatalf("%s = %#v, want %#v", label, got, want)
							}
						}
						presets := map[string]any{"Common": map[string]any{"sentinel": "preset"},
							"AVCaptureSessionPresetPhoto": map[string]any{}, "AVCaptureSessionPreset1920x1080": map[string]any{}, "AVCaptureSessionPresetHigh60": map[string]any{}}
						device := func(name string, ownPresets bool) map[string]any {
							multi := map[string]any{}
							if ownPresets {
								multi["AVCaptureSessionPresets"] = presets
							}
							d := map[string]any{"uniqueName": name, "MultiStream": multi,
								"sentinel": map[string]any{"owner": name, "geometricDistortionCorrection": "keep"}, "smoothAutoFocusSupported": true}
							if name == ultraWideCamera {
								d["baseCaptureDeviceUniqueName"] = "Back Camera"
							}
							if correction != nil {
								d["geometricDistortionCorrection"] = correction
							}
							if expands != nil {
								d["GeometricDistortionCorrectionExpandsImageDimensions"] = expands
							}
							return d
						}
						devices := []any{device("Back Camera", true), device(tc.front, true)}
						if tc.profileUltra {
							devices = append(devices, device(ultraWideCamera, false))
						}
						mic := map[string]any{"uniqueName": "Microphone", "sentinel": "audio", "geometricDistortionCorrection": true,
							"GeometricDistortionCorrectionExpandsImageDimensions": false, "AudioPresets": map[string]any{"keep": true}}
						devices = append(devices, mic, device("Back Dual Wide Camera", true), device("Front Virtual Camera", true))
						source, err := plist.Marshal(map[string]any{"AVCaptureDevices": devices}, plist.BinaryFormat)
						if err != nil {
							t.Fatal(err)
						}
						pixel, focal, aperture := [3]float64{1.0, 0.8, 1.2}, [3]float64{5.0, 2.0, 3.0}, [3]float64{1.8, 2.2, 2.0}
						autofocus, sizes := [3]bool{true, false, false}, [3][2]int{{4032, 3024}, {2304, 1728}, {3264, 2448}}
						lenses := map[string]cameraLens{}
						for i, name := range []string{"Back Camera", ultraWideCamera, "Front Camera"} {
							if name == ultraWideCamera && !tc.inventoryUltra {
								continue
							}
							lenses[name] = cameraLens{Width: sizes[i][0], Height: sizes[i][1], MaxFrameRate: fps,
								PixelSize: &pixel[i], FocalLength: &focal[i], LensFNumber: &aperture[i], HasAutoFocus: &autofocus[i]}
						}
						prepare := func(input []byte, withMic bool) []byte {
							t.Helper()
							out, err := configureCameraProfile(input, lenses, withMic)
							if err != nil {
								t.Fatal(err)
							}
							return out
						}
						// Microphone toggles reprepare from saved source, just as cameraCmd does.
						for _, withMic := range []bool{false, true, false} {
							out := prepare(source, withMic)
							var got map[string]any
							if _, err := plist.Unmarshal(out, &got); err != nil {
								t.Fatal(err)
							}
							equal("repeat preparation", prepare(out, withMic), out)
							seen := map[string]bool{}
							for _, entry := range got["AVCaptureDevices"].([]any) {
								d := entry.(map[string]any)
								name := d["uniqueName"].(string)
								equal(name+" duplicate", seen[name], false)
								seen[name] = true
								if name == "Microphone" {
									equal("microphone enabled", withMic, true)
									equal("untouched microphone", d, mic)
									continue
								}
								lens, ok := lenses[name]
								if !ok {
									t.Fatalf("unexpected camera %q", name)
								}
								originalName := map[string]string{"Back Camera": "Back Camera", ultraWideCamera: ultraWideCamera, "Front Camera": tc.front}[name]
								if name == ultraWideCamera {
									equal("ultra base linkage", d["baseCaptureDeviceUniqueName"], "Back Camera")
								}
								equal(name+" sentinel", d["sentinel"], map[string]any{"owner": originalName, "geometricDistortionCorrection": "keep"})
								for _, key := range []string{"geometricDistortionCorrection", "GeometricDistortionCorrectionExpandsImageDimensions"} {
									_, present := d[key]
									equal(name+" "+key+" present", present, false)
								}
								equal(name+" optics", d["iDroidLensProperties"], map[string]any{"PixelSize": *lens.PixelSize, "FocalLength": *lens.FocalLength, "LensFNumber": *lens.LensFNumber})
								equal(name+" autofocus", d["hasAutoFocus"], *lens.HasAutoFocus)
								equal(name+" stream", d["iDroidStream"], map[string]uint64{"Back Camera": 5, ultraWideCamera: 6, "Front Camera": 7}[name])
								equal(name+" port", d["iDroidPortType"], map[string]string{"Back Camera": "PortTypeBack", ultraWideCamera: "PortTypeBackSuperWide", "Front Camera": "PortTypeFront"}[name])
								multi := d["MultiStream"].(map[string]any)
								ps := multi["AVCaptureSessionPresets"].(map[string]any)
								equal(name+" preset names", len(ps), len(presets))
								equal(name+" Common preset", ps["Common"] != nil, true)
								physical := fmt.Sprintf("%dx%d", lens.Width, lens.Height)
								for preset, format := range map[string]string{"AVCaptureSessionPresetPhoto": physical, "AVCaptureSessionPreset1920x1080": "1920x1080", "AVCaptureSessionPresetHigh60": "720p30"} {
									rate := uint64(30)
									if preset == "AVCaptureSessionPresetHigh60" {
										rate = uint64(fps)
									}
									equal(name+" "+preset, ps[preset], map[string]any{"DeviceFormat": format, "MinFrameRate": uint64(15), "MaxFrameRate": rate})
								}
								formats := multi["AVCaptureDeviceFormats"].(map[string]any)
								geometry := func(w, h, rate int) map[string]any {
									return map[string]any{"Width": uint64(w), "Height": uint64(h), "CaptureStreamFormat": physical, "MaxFrameRateOverride": uint64(rate)}
								}
								equal(name+" photo", formats[physical], geometry(lens.Width, lens.Height, 30))
								equal(name+" 1080p", formats["1920x1080"], geometry(1920, 1080, fps))
								equal(name+" physical stream", multi["FigCaptureStreamFormats"], map[string]any{physical: map[string]any{"SensorWidth": uint64(lens.Width), "SensorHeight": uint64(lens.Height), "MaxFrameRate": uint64(fps)}})
							}
							for name := range lenses {
								equal(name+" retained", seen[name], name != ultraWideCamera || tc.profileUltra)
							}
							equal("microphone retained", seen["Microphone"], withMic)
						}
					})
				}
			}
		}
	}
}
