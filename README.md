ofxSplat
=====================================

A 3D Gaussian Splatting renderer addon for openFrameworks.

Introduction
-------------
This is a [3D Gaussian Splatting](https://repo-sam.inria.fr/fungraph/3d-gaussian-splatting/) renderer modeled after [antimatter15's WebGL](https://github.com/antimatter15/splat) implementation.
You can create a splat from a video following the writeup by Alex Carlier [here](https://www.reshot.ai/3d-gaussian-splatting).
You can read more about the creative process behind the original addon [here](https://www.media.mit.edu/posts/splat/).

Changes from the original
-------------
### Rendering fixes
- **Spherical harmonics color**: `f_rest` coefficients are stored channel-major (RRR…GGG…BBB) in PLY files; they are now reordered to RGB-interleaved before upload, so view-dependent color is correct.
- **View direction for SH**: the camera position is passed in model space, instead of using the view-space position.
- **Aspect ratio**: the focal length is derived from the vertical FOV for both axes, so splats no longer stretch when the window is resized.
- **Depth sort precision**: depth is computed in float in the same scaled space as the shader and bucketed over the full range, so dense scenes sort correctly.
- **Low-pass filter**: the 2D covariance is dilated by 0.3 px² (standard 3DGS), with opacity compensation for data trained with anti-aliasing (auto-detected from the Postshot header comment `anti_aliasing=1`).
- **Orientation**: optional Y flip to convert from COLMAP (Y-down) to openFrameworks (Y-up).
- **Quaternion precision**: rotations are used as float instead of being quantized to 8 bits.

### Performance / memory
- **Instanced rendering**: per-splat data (64 floats) is stored once in a buffer texture and one quad is drawn per splat with instancing. GPU memory for 3.5M splats dropped from ~4.7 GB to ~0.86 GB, which also fixes artifacts with GPU buffers larger than 4 GB.
- **Background depth sort**: the depth sort runs on a worker thread and only when the camera changes.
- **Loading**: optional limit on the number of splats and an opacity threshold; CPU-side data is released after upload.
- Fixed an out-of-bounds read when uploading vertex attributes.

### Features
- Color grading: tint, brightness, contrast, saturation, temperature, opacity scale
- Background color (composited behind the splats)
- Splat size scale (soft / blurry look)
- Reverse sort (shows the back side, usable as an effect)
- Automatic camera fitting to the data

Requirements
------------
- openFrameworks **0.12.1** (tested on Windows / Visual Studio 2022)
- C++17
- OpenGL **3.2+** (buffer textures and instanced drawing). Tested on NVIDIA RTX 5080.
- The example uses [ofxImGui](https://github.com/jvcleave/ofxImGui)

Installation
------------
1. Put this folder into `openFrameworks/addons/` as `ofxSplat`.
2. Create or update your project with the projectGenerator, adding **ofxSplat** (and **ofxImGui** for the example).
3. The shaders are loaded from `addons/ofxSplat/shaders/`. The path is relative to `bin/data` and assumes your project is three levels below the openFrameworks root (e.g. `apps/myApps/myApp`). If your project lives elsewhere, edit `kShaderPath` in `src/ofxSplat.cpp`.

### Visual Studio notes
- Set **C++ Language Standard** to `ISO C++17` (`/std:c++17`).
- If you get `'filesystem': a symbol with this name already exists`, add `/Zc:__cplusplus` to **C/C++ → Command Line → Additional Options**.

Use
------------
```cpp
// ofApp.h
#include "ofxSplat.h"
ofxSplat splat;

// ofApp.cpp
void ofApp::setup() {
	ofGLWindowSettings settings;   // in main.cpp: request OpenGL 3.2 or later
	// settings.setGLVersion(3, 2);

	splat.fitDistance = 1.0f;                 // camera distance relative to the data radius
	splat.setup("pointcloud.ply", 0, 0.0f);   // file in bin/data, max splats (0 = all), min opacity
}

void ofApp::update() {
	splat.update();
}

void ofApp::draw() {
	splat.draw();   // clears the screen; draw your UI after this
}
```

`main.cpp` must create an OpenGL 3.2+ context:
```cpp
ofGLWindowSettings settings;
settings.setGLVersion(3, 2);
settings.setSize(1920, 1080);
auto window = ofCreateWindow(settings);
ofRunApp(window, std::make_shared<ofApp>());
ofRunMainLoop();
```

### Parameters
All parameters are public members and can be changed at any time.

| Member | Default | Description |
|---|---|---|
| `fitDistance` | `1.5` | Camera distance relative to the data radius (set before `setup()`) |
| `flipY` | `true` | Rotate 180° around X (COLMAP Y-down → OF Y-up) |
| `bgColor` | `(60, 60, 60)` | Background color |
| `tint` | white | Color multiplier |
| `brightness` | `0` | Brightness offset |
| `contrast` | `1` | Contrast |
| `saturation` | `1` | Saturation (0 = grayscale) |
| `temperature` | `0` | Color temperature (-0.5 cool … 0.5 warm) |
| `alphaScale` | `1` | Opacity multiplier |
| `splatScale` | `1` | Splat size multiplier (>1 = softer) |
| `antiAliased` | auto | Opacity compensation for anti-aliased training data |
| `reverseSort` | `false` | Draw far-to-near (shows the back side) |
| `cam` | | The `ofEasyCam` used for rendering |

Supported PLY format
------------
Standard 3D Gaussian Splatting PLY (binary little endian) with:
`x y z`, `f_dc_0..2`, `f_rest_0..44` (SH degree 3), `opacity`, `scale_0..2`, `rot_0..3`.
Files exported from Postshot and SuperSplat (uncompressed) work. Compressed PLY formats are not supported.

Example
------------
`example/` is a viewer with an ImGui panel:
- **Load PLY...** button, `o` key, or drag & drop a `.ply` file (nothing is loaded at startup)
- Color grading, background, splat scale, flip Y, reverse sort
- Settings are saved to `bin/data/settings.json` (`s` key)
- `g` toggles the GUI

Known limitations
------------
- The depth sort runs on the CPU, so very large scenes may show sorting lag while the camera moves quickly.
- Up to 16,777,216 splats (splat indices are passed as float).

Compatibility
------------
openFrameworks 0.12.1 (the original addon targeted OF 0.10 and 0.11).

Credit
------------
Original addon by [Char Stiles](https://github.com/CharStiles/ofxSplat).
Thanks to Zach Lieberman for writing the meat of the original renderer, from the VBO, fixing the shaders, to the sorting and beyond.
Originally developed at the [Future Sketches Group](https://www.media.mit.edu/groups/future-sketches/overview/) at the [MIT Media Lab](https://www.media.mit.edu/).

Based on [antimatter15/splat](https://github.com/antimatter15/splat).

License
-------
[MIT License](https://en.wikipedia.org/wiki/MIT_License). See `LICENSE`.
This fork keeps the original copyright notice; modifications are also released under the MIT License.
