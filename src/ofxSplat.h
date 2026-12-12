#pragma once

#include "ofMain.h"
#include <vector>
#include <cstdint>

// ---- Rendering path per platform ----
//  Windows / Linux : OpenGL 4.3 compute shaders. Culling, projection and a radix sort
//                    run on the GPU every frame. main.cpp: settings.setGLVersion(4, 3)
//  macOS           : OpenGL 4.1 at most (no compute shaders). The depth sort runs on a
//                    CPU worker thread and the projection runs in the vertex shader.
//                    main.cpp: settings.setGLVersion(4, 1)
// Define OFXSPLAT_USE_COMPUTE (0 or 1) before including this header to override.
#ifndef OFXSPLAT_USE_COMPUTE
	#if defined(TARGET_WIN32) || defined(TARGET_LINUX)
		#define OFXSPLAT_USE_COMPUTE 1
	#elif defined(TARGET_OSX)
		#define OFXSPLAT_USE_COMPUTE 0
	#else
		#define OFXSPLAT_USE_COMPUTE 0   // other platforms: CPU sort fallback
	#endif
#endif

#if !OFXSPLAT_USE_COMPUTE
	#include <thread>
	#include <mutex>
	#include <condition_variable>
#endif

class ofxSplat {
public:
	// pointCloud : PLY file name in bin/data
	// maxSplats  : maximum number of splats to load (0 = no limit)
	// minOpacity : splats with opacity (after sigmoid) below this are skipped
	void setup(string pointCloud, size_t maxSplats = 0, float minOpacity = 0.0f);
	void update();
	void draw();

	~ofxSplat();

	// True after a PLY file has been loaded successfully
	bool isLoaded() const { return !positions.empty(); }
	size_t getNumSplats() const { return positions.size(); }

	// Built-in orbit camera (fitted to the data on load)
	ofEasyCam cam;

	// Camera used for rendering. Pass nullptr to go back to the built-in orbit camera.
	void setCamera(ofCamera* camera) { activeCam = camera ? camera : &cam; }
	ofCamera& getCamera() { return *activeCam; }

	// Re-place the orbit camera so the whole scene is visible
	void fitCamera();

	// Radius of the loaded scene in world units (90th percentile, after scaling)
	float getFitRadius() const { return fitRadius; }

	// Camera distance relative to the data radius (smaller = closer).
	// Set before setup().
	float fitDistance = 1.5f;

	// Flip upside down (COLMAP is Y-down, OF is Y-up)
	bool flipY = true;

	// Background color (default: dark gray)
	ofFloatColor bgColor = ofColor(60, 60, 60);

	// Color grading parameters (sent to the shader every frame)
	ofFloatColor tint = ofFloatColor(1.0f, 1.0f, 1.0f);
	float brightness  = 0.0f;
	float contrast    = 1.0f;
	float saturation  = 1.0f;
	float temperature = 0.0f;
	float alphaScale  = 1.0f;

	// Splat size multiplier (1 = original, >1 = softer / blurrier look)
	float splatScale = 1.0f;

	// Hide splats larger than this, as a fraction of the scene radius (0 = off).
	// Useful for removing big floaters (e.g. lens flare blobs).
	float maxSplatSize = 0.0f;

	// Data trained with anti-aliasing (auto-detected from the PLY header)
	bool antiAliased = false;

	// Debug: reproduce the original color bug
	bool legacyShOrder = false;

	// Reverse the depth sort order (shows the back side; used as an effect)
	bool reverseSort = false;

private:
	ofCamera* activeCam = &cam;
	float fitRadius = 1.0f;

	ofShader shader;

	// Unit quad (4 corners) drawn once per splat with instancing
	ofVbo quadVbo;

	// Per-splat data on the GPU
	ofBufferObject geomBuffer;   // 4 vec4 per splat (position, opacity, color, covariance)
	ofBufferObject shBuffer;     // 24 uints per splat (SH as half floats)

	// Splat centers (model space, unscaled), used for camera fitting
	std::vector<glm::vec3> positions;

#if OFXSPLAT_USE_COMPUTE
	// ---- GPU culling + projection + radix sort (compute shaders) ----
	// Every frame: (1) cull and (2) project the visible splats (screen quad + color),
	// (3) sort them with a 4-pass 8-bit LSD radix sort, then (4) draw them in order
	// with glDrawArraysIndirect. Nothing is read back to the CPU.
	bool loadComputeShaders();
	void runGpuSort(const glm::mat4& view, const glm::mat4& projection,
	                const glm::vec3& camLocal, float focal, const glm::vec2& viewportSize);
	void drawSorted();

	bool computeReady = false;
	ofShader projectShader;
	ofShader histShader;
	ofShader scanBlocksShader;
	ofShader scanDigitsShader;
	ofShader scatterShader;

	ofBufferObject keysA, valsA;   // ping-pong buffers; the final sorted result ends up in A
	ofBufferObject keysB, valsB;
	ofBufferObject histBuffer;     // per-block digit counts (digit-major)
	ofBufferObject digitBuffer;    // 256 digit totals / offsets
	ofBufferObject projectedBuffer; // per visible splat: screen quad + color (2 uvec4)
	ofBufferObject drawCmdBuffer;  // DrawArraysIndirectCommand; instanceCount = visible splats
	GLuint numSortBlocks = 0;
#else
	// ---- CPU sort path (macOS: no compute shaders in OpenGL 4.1) ----
	// The vertex shader reads the per-splat data through buffer textures and
	// projects each splat. The depth sort runs on a worker thread when the
	// camera changes; draw() uploads the newest finished order.
	ofTexture geomTex;           // geomBuffer as RGBA32F buffer texture
	ofTexture shTex;             // shBuffer as RGBA32UI buffer texture

	ofBufferObject sortBuffer;   // per-instance splat index (float) in sorted order
	std::vector<float> sortedIdx;

	void startSortThread();
	void stopSortThread();
	void sortThreadFunc();

	struct SortScratch {
		std::vector<float> depthKeys;
		std::vector<int32_t> depths;
		std::vector<uint32_t> counts;
		std::vector<uint32_t> starts;
	};
	void computeSort(const glm::mat4& projview, bool reverse, std::vector<float>& out, SortScratch& scratch);

	std::thread sortThread;
	std::mutex sortMutex;
	std::condition_variable sortCv;
	bool sortRequested = false;     // guarded by sortMutex
	bool sortExit = false;          // guarded by sortMutex
	bool sortResultReady = false;   // guarded by sortMutex
	glm::mat4 reqProjView;          // guarded by sortMutex
	bool reqReverse = false;        // guarded by sortMutex
	std::vector<float> sortResult;  // guarded by sortMutex

	// Last request sent from draw() (main thread only)
	glm::mat4 lastProjView;
	bool lastReverse = false;
	bool hasLastRequest = false;

	// Work buffers used only by the sort thread
	std::vector<float> sortWork;
	SortScratch workerScratch;
#endif
};
