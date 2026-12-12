#include "ofxSplat.h"
#include "ply.h"
#include <glm/gtc/packing.hpp>
#include <cstdint>
#include <cstring>
#include <cmath>
#include <vector>
#include <string>
#include <sstream>
#include <algorithm>
#include <limits>
#include <fstream>

namespace {
	// Path to the addon's shader folder, relative to bin/data.
	// Assumes the project lives 3 levels below the OF root (e.g. apps/myApps/myApp).
	const std::string kShaderPath = "../../../../../addons/ofxSplat/shaders/";

	// Geometry SSBO: 4 vec4 (16 floats) per splat
	constexpr int kGeomFloatsPerSplat = 16;

	// SH SSBO: 24 uints (48 half floats) per splat
	constexpr int kShUintsPerSplat = 24;

#if OFXSPLAT_USE_COMPUTE
	// Projected data per visible splat: 2 uvec4 = 32 bytes
	constexpr int kProjectedBytesPerSplat = 32;
#else
	// Buffer texture texels per splat (CPU sort path)
	constexpr int kShTexelsPerSplat = kShUintsPerSplat / 4;

	// Splat indices are passed to the vertex shader as float; exact up to 2^24
	constexpr size_t kMaxExactFloatIndex = 16777216;
#endif

	// Must match 'scaler' in vert.glsl
	constexpr float kPositionScale = 300.0f;

#if OFXSPLAT_USE_COMPUTE
	// GPU radix sort: one block = 256 threads x 16 elements (must match the .comp files)
	constexpr GLuint kSortBlockSize = 256 * 16;

	// Cap for compute dispatch sizes (the projection pass uses a grid-stride loop)
	constexpr GLuint kMaxGroups = 65535;

	// Shaders for the compute path (OpenGL 4.3)
	const std::string kVertShader = "vert.glsl";
	const std::string kFragShader = "frag.glsl";
	constexpr int kRequiredGLMajor = 4;
	constexpr int kRequiredGLMinor = 3;
#else
	// Shaders for the CPU sort path (OpenGL 4.1, macOS)
	const std::string kVertShader = "vert_legacy.glsl";
	const std::string kFragShader = "frag_legacy.glsl";
	constexpr int kRequiredGLMajor = 4;
	constexpr int kRequiredGLMinor = 1;
#endif

	// Read the PLY header text and the property names of the "vertex" element
	bool readPlyHeader(const std::string& filename, std::string& header, std::vector<std::string>& vertexProps) {
		std::ifstream f(filename, std::ios::binary);
		if (!f.is_open()) return false;

		std::string head(65536, '\0');
		f.read(&head[0], head.size());
		head.resize((size_t)f.gcount());
		const size_t end = head.find("end_header");
		if (end == std::string::npos) return false;
		header = head.substr(0, end);

		std::istringstream ss(header);
		std::string line;
		bool inVertex = false;
		while (std::getline(ss, line)) {
			if (!line.empty() && line.back() == '\r') line.pop_back();
			std::istringstream ls(line);
			std::string word;
			ls >> word;
			if (word == "element") {
				std::string name;
				ls >> name;
				inVertex = (name == "vertex");
			} else if (word == "property" && inVertex) {
				std::string type, name;
				ls >> type;
				if (type == "list") continue;   // list properties are not used
				ls >> name;
				vertexProps.push_back(name);
			}
		}
		return true;
	}

	// Pick 'count' rows evenly from 'rows'
	void thinRows(std::vector<size_t>& rows, size_t count) {
		if (count == 0 || rows.size() <= count) return;
		std::vector<size_t> thinned;
		thinned.reserve(count);
		const double step = (double)rows.size() / (double)count;
		for (size_t i = 0; i < count; ++i) {
			thinned.push_back(rows[(size_t)(i * step)]);
		}
		rows.swap(thinned);
	}
}

//--------------------------------------------------------------
// pointCloud : PLY file name in bin/data (or an absolute path)
// maxSplats  : maximum number of splats to load (0 = no limit)
// minOpacity : splats with opacity (0..1) below this are skipped
//--------------------------------------------------------------
void ofxSplat::setup(string pointCloud, size_t maxSplats, float minOpacity){
#if !OFXSPLAT_USE_COMPUTE
	// Stop a running sort thread before replacing the data (setup may be called again)
	stopSortThread();
	hasLastRequest = false;
#endif
	positions.clear();

	// Check the OpenGL version required by this platform's rendering path
	GLint glMajor = 0, glMinor = 0;
	glGetIntegerv(GL_MAJOR_VERSION, &glMajor);
	glGetIntegerv(GL_MINOR_VERSION, &glMinor);
	if (glMajor < kRequiredGLMajor || (glMajor == kRequiredGLMajor && glMinor < kRequiredGLMinor)) {
		std::cerr << "ofxSplat: OpenGL " << kRequiredGLMajor << "." << kRequiredGLMinor
		          << "+ is required (current " << glMajor << "." << glMinor
		          << "). Use settings.setGLVersion(" << kRequiredGLMajor << ", " << kRequiredGLMinor
		          << ") in main.cpp." << endl;
		return;
	}

#if OFXSPLAT_USE_COMPUTE
	if (!computeReady) {
		computeReady = loadComputeShaders();
		if (!computeReady) return;
	}
#endif

	if (!shader.load(kShaderPath + kVertShader, kShaderPath + kFragShader)) {
		std::cerr << "ofxSplat: failed to load shaders from " << ofToDataPath(kShaderPath, true) << endl;
	}

	const std::string filename = ofToDataPath(pointCloud);

	// ---- Check the header before reading (avoid crashes on unsupported files) ----
	std::string header;
	std::vector<std::string> props;
	if (!readPlyHeader(filename, header, props)) {
		std::cerr << "ofxSplat: cannot read PLY header: " << filename << endl;
		return;
	}
	auto has = [&](const std::string& name) {
		return std::find(props.begin(), props.end(), name) != props.end();
	};

	if (header.find("element chunk") != std::string::npos) {
		std::cerr << "ofxSplat: compressed PLY is not supported. Re-export it as an uncompressed PLY (e.g. with SuperSplat)." << endl;
		return;
	}

	const char* required[] = {
		"x", "y", "z",
		"rot_0", "rot_1", "rot_2", "rot_3",
		"scale_0", "scale_1", "scale_2",
		"f_dc_0", "f_dc_1", "f_dc_2"
	};
	for (const char* name : required) {
		if (!has(name)) {
			std::cerr << "ofxSplat: missing property '" << name << "' (not a 3D Gaussian Splatting PLY?)" << endl;
			return;
		}
	}

	// Opacity: "opacity" is a logit (needs sigmoid), "opacity_linear" is already 0..1
	const bool linearOpacity = !has("opacity") && has("opacity_linear");
	if (!has("opacity") && !linearOpacity) {
		std::cerr << "ofxSplat: missing property 'opacity' / 'opacity_linear'" << endl;
		return;
	}

	// Number of SH rest coefficients (0, 9, 24 or 45 = degree 0..3), channel-major
	int numRest = 0;
	while (numRest < 45 && has("f_rest_" + std::to_string(numRest))) numRest++;
	const int restPerChannel = numRest / 3;

	// Anti-aliased training (Postshot anti_aliasing=1, or mip render mode)
	antiAliased = header.find("anti_aliasing=1") != std::string::npos
	           || header.find("SplatRenderMode: mip") != std::string::npos;

	cout << "ofxSplat: opacity = " << (linearOpacity ? "linear" : "logit")
	     << ", SH rest = " << numRest
	     << ", anti-aliased = " << (antiAliased ? "yes" : "no") << endl;

	ply::PlyFile ply(filename);

	// Create accessors
	const auto x = ply.accessor<float>("x");
	const auto y = ply.accessor<float>("y");
	const auto z = ply.accessor<float>("z");
	const auto opacity = ply.accessor<float>(linearOpacity ? "opacity_linear" : "opacity");
	const auto scale_0 = ply.accessor<float>("scale_0");
	const auto scale_1 = ply.accessor<float>("scale_1");
	const auto scale_2 = ply.accessor<float>("scale_2");
	const auto rot_qw = ply.accessor<float>("rot_0");
	const auto rot_qx = ply.accessor<float>("rot_1");
	const auto rot_qy = ply.accessor<float>("rot_2");
	const auto rot_qz = ply.accessor<float>("rot_3");
	const auto f_dc_0 = ply.accessor<float>("f_dc_0");
	const auto f_dc_1 = ply.accessor<float>("f_dc_1");
	const auto f_dc_2 = ply.accessor<float>("f_dc_2");

	std::vector<ply::PlyAccessor<float>> sh;
	sh.reserve(numRest);
	for (int i = 0; i < numRest; ++i){
		sh.push_back(ply.accessor<float>("f_rest_" + std::to_string(i)));
	}

	auto opacityOf = [&](size_t row) {
		const float o = opacity(row);
		return linearOpacity ? ofClamp(o, 0.0f, 1.0f) : 1.f / (1.f + std::exp(-o));
	};

	const size_t numRows = ply.num_vertices();

	// Scale: usually stored as log (mostly negative values); detect linear scales
	bool logScale = false;
	for (size_t row = 0; row < numRows; row += 97) {
		if (scale_0(row) < 0.0f) { logScale = true; break; }
	}
	cout << "ofxSplat: scale = " << (logScale ? "log" : "linear") << endl;

	// ---- Select rows to load ----
	// Pass 1: opacity filter
	std::vector<size_t> rows;
	rows.reserve(numRows);
	for (size_t row = 0; row < numRows; ++row) {
		if (opacityOf(row) >= minOpacity) rows.push_back(row);
	}

	// Pass 2: user limit
	thinRows(rows, maxSplats);

#if OFXSPLAT_USE_COMPUTE
	// Pass 3: hardware limit (largest SSBO; the SH buffer is the biggest per splat)
	GLint64 maxSsboBytes = 0;
	glGetInteger64v(GL_MAX_SHADER_STORAGE_BLOCK_SIZE, &maxSsboBytes);
	const size_t hwLimit = (size_t)maxSsboBytes / (kShUintsPerSplat * sizeof(uint32_t));
#else
	// Pass 3: hardware limits (buffer texture size, float index precision)
	GLint maxTexels = 0;
	glGetIntegerv(GL_MAX_TEXTURE_BUFFER_SIZE, &maxTexels);
	const size_t hwLimit = std::min((size_t)maxTexels / kShTexelsPerSplat, kMaxExactFloatIndex);
#endif
	if (rows.size() > hwLimit) {
		std::cerr << "ofxSplat: " << rows.size() << " splats exceed the GPU limit, thinning to " << hwLimit << endl;
		thinRows(rows, hwLimit);
	}

	cout << "ofxSplat: loading " << rows.size() << " / " << numRows << " splats" << endl;
	if (rows.empty()) {
		std::cerr << "ofxSplat: no splats loaded from " << filename << endl;
		return;
	}
	const size_t numSplats = rows.size();

	// ---- Center ----
	glm::dvec3 center(0.0);
	for (size_t row : rows) {
		center += glm::dvec3(x(row), y(row), z(row));
	}
	center /= (double)numSplats;

	// ---- Geometry buffer (built directly from the file, no intermediate copy) ----
	{
		std::vector<float> geom(numSplats * kGeomFloatsPerSplat, 0.0f);
		positions.resize(numSplats);

		for (size_t i = 0; i < numSplats; ++i) {
			const size_t row = rows[i];

			const glm::vec3 p(
				(float)(x(row) - center.x),
				(float)(y(row) - center.y),
				(float)(z(row) - center.z));
			positions[i] = p;

			double sc[3] = { scale_0(row), scale_1(row), scale_2(row) };
			if (logScale) {
				for (int k = 0; k < 3; ++k) sc[k] = std::exp(sc[k]);
			}

			// Normalized quaternion (w, x, y, z)
			double qw = rot_qw(row), qx = rot_qx(row), qy = rot_qy(row), qz = rot_qz(row);
			const double qlen = std::sqrt(qw * qw + qx * qx + qy * qy + qz * qz);
			if (qlen > 0.0) { qw /= qlen; qx /= qlen; qy /= qlen; qz /= qlen; }
			else { qw = 1.0; qx = qy = qz = 0.0; }

			// Rotation matrix, scaled
			double M[9];
			M[0] = 1.0 - 2.0 * (qy * qy + qz * qz);
			M[1] = 2.0 * (qx * qy + qw * qz);
			M[2] = 2.0 * (qx * qz - qw * qy);
			M[3] = 2.0 * (qx * qy - qw * qz);
			M[4] = 1.0 - 2.0 * (qx * qx + qz * qz);
			M[5] = 2.0 * (qy * qz + qw * qx);
			M[6] = 2.0 * (qx * qz + qw * qy);
			M[7] = 2.0 * (qy * qz - qw * qx);
			M[8] = 1.0 - 2.0 * (qx * qx + qy * qy);
			for (int j = 0; j < 9; ++j) {
				M[j] *= sc[j / 3];
			}

			// 3D covariance (upper triangle)
			float* d = &geom[i * kGeomFloatsPerSplat];
			d[0]  = p.x;
			d[1]  = p.y;
			d[2]  = p.z;
			d[3]  = opacityOf(row);
			d[4]  = f_dc_0(row);
			d[5]  = f_dc_1(row);
			d[6]  = f_dc_2(row);
			d[7]  = (float)(M[0] * M[0] + M[3] * M[3] + M[6] * M[6]);   // sigma0
			d[8]  = (float)(M[0] * M[1] + M[3] * M[4] + M[6] * M[7]);   // sigma1
			d[9]  = (float)(M[0] * M[2] + M[3] * M[5] + M[6] * M[8]);   // sigma2
			d[10] = (float)(M[1] * M[1] + M[4] * M[4] + M[7] * M[7]);   // sigma3
			d[11] = (float)(M[1] * M[2] + M[4] * M[5] + M[7] * M[8]);   // sigma4
			d[12] = (float)(M[2] * M[2] + M[5] * M[5] + M[8] * M[8]);   // sigma5
		}

		geomBuffer.allocate(geom, GL_STATIC_DRAW);
#if !OFXSPLAT_USE_COMPUTE
		geomTex.allocateAsBufferTexture(geomBuffer, GL_RGBA32F);
#endif
		cout << "ofxSplat: GPU geometry buffer " << geom.size() * sizeof(float) / (1024.0 * 1024.0) << " MB" << endl;
	}   // geom released here

	// ---- SH buffer (half floats, RGB-interleaved) ----
	{
		std::vector<uint32_t> shData(numSplats * kShUintsPerSplat, 0u);
		float rest[45];
		float shi[48];

		for (size_t i = 0; i < numSplats; ++i) {
			const size_t row = rows[i];
			for (int j = 0; j < numRest; ++j) rest[j] = sh[j](row);

			// Reorder from channel-major (RRR..GGG..BBB) to interleaved (RGB, RGB, ...)
			std::fill(shi, shi + 48, 0.0f);
			for (int k = 0; k < restPerChannel; ++k) {
				shi[k * 3 + 0] = rest[k];                        // R
				shi[k * 3 + 1] = rest[k + restPerChannel];       // G
				shi[k * 3 + 2] = rest[k + restPerChannel * 2];   // B
			}

			uint32_t* out = &shData[i * kShUintsPerSplat];
			for (int w = 0; w < kShUintsPerSplat; ++w) {
				out[w] = glm::packHalf2x16(glm::vec2(shi[w * 2], shi[w * 2 + 1]));
			}
		}

		shBuffer.allocate(shData, GL_STATIC_DRAW);
#if !OFXSPLAT_USE_COMPUTE
		shTex.allocateAsBufferTexture(shBuffer, GL_RGBA32UI);
#endif
		cout << "ofxSplat: GPU SH buffer " << shData.size() * sizeof(uint32_t) / (1024.0 * 1024.0) << " MB" << endl;
	}   // shData released here

	// Unit quad as a triangle strip, shared by all instances
	const glm::vec3 corners[4] = {
		glm::vec3(-2, -2, 0),
		glm::vec3( 2, -2, 0),
		glm::vec3(-2,  2, 0),
		glm::vec3( 2,  2, 0)
	};
	quadVbo.clear();
	quadVbo.setVertexData(corners, 4, GL_STATIC_DRAW);

#if OFXSPLAT_USE_COMPUTE
	// ---- Buffers for GPU culling + radix sort ----
	const GLsizeiptr indexBytes = (GLsizeiptr)(numSplats * sizeof(GLuint));
	keysA.allocate(indexBytes, GL_DYNAMIC_COPY);
	valsA.allocate(indexBytes, GL_DYNAMIC_COPY);
	keysB.allocate(indexBytes, GL_DYNAMIC_COPY);
	valsB.allocate(indexBytes, GL_DYNAMIC_COPY);

	projectedBuffer.allocate((GLsizeiptr)numSplats * kProjectedBytesPerSplat, GL_DYNAMIC_COPY);

	numSortBlocks = (GLuint)((numSplats + kSortBlockSize - 1) / kSortBlockSize);
	histBuffer.allocate((GLsizeiptr)numSortBlocks * 256 * sizeof(GLuint), GL_DYNAMIC_COPY);
	digitBuffer.allocate(256 * sizeof(GLuint), GL_DYNAMIC_COPY);

	const GLuint initialCmd[4] = { 4, 0, 0, 0 };   // vertCount, instanceCount, first, baseInstance
	drawCmdBuffer.allocate(sizeof(initialCmd), initialCmd, GL_DYNAMIC_DRAW);

	cout << "ofxSplat: GPU sort / projection buffers "
	     << (indexBytes * 4 + (GLsizeiptr)numSplats * kProjectedBytesPerSplat) / (1024.0 * 1024.0) << " MB" << endl;
#else
	// ---- CPU sort path: per-instance splat index (initially 0..N-1) ----
	sortedIdx.resize(numSplats);
	for (size_t i = 0; i < numSplats; ++i) sortedIdx[i] = (float)i;
	sortBuffer.allocate(sortedIdx, GL_DYNAMIC_DRAW);

	shader.begin();
	const int idxLoc = shader.getAttributeLocation("splatIndex");
	if (idxLoc < 0) {
		std::cerr << "ofxSplat: attribute not found: splatIndex" << endl;
	} else {
		quadVbo.setAttributeBuffer(idxLoc, sortBuffer, 1, sizeof(float), 0);
		quadVbo.setAttributeDivisor(idxLoc, 1);   // advance once per instance
	}
	shader.end();

	startSortThread();
#endif

	// ---- Fit the camera to the data ----
	// Use the 90th percentile radius so stray outlier splats don't push the camera away
	std::vector<float> radii;
	radii.reserve(numSplats);
	for (const auto& p : positions) {
		const float rr = glm::length(p);
		if (std::isfinite(rr)) radii.push_back(rr);   // skip NaN / Inf
	}
	float radius = 1.0f;
	if (!radii.empty()) {
		const size_t k = std::min(radii.size() - 1, (size_t)(radii.size() * 0.9));
		std::nth_element(radii.begin(), radii.begin() + k, radii.end());
		radius = std::max(radii[k] * kPositionScale, 0.001f);
	}
	fitRadius = radius;
	cout << "ofxSplat: fit radius: " << fitRadius << endl;

	fitCamera();
}

//--------------------------------------------------------------
// Place the orbit camera so the whole scene is visible
//--------------------------------------------------------------
void ofxSplat::fitCamera(){
	cam.setTarget(glm::vec3(0.0f));
	cam.setDistance(fitRadius * fitDistance);
	cam.setNearClip(fitRadius * 0.001f);
	cam.setFarClip(fitRadius * 100.0f);
}

//--------------------------------------------------------------
void ofxSplat::update(){
	// Shader hot-reload disabled. To enable it while editing shaders, uncomment:
	// if (ofGetFrameNum() % 60 == 0){
	//     shader.load(kShaderPath + "vert.glsl", kShaderPath + "frag.glsl");
	// }
}

//--------------------------------------------------------------
void ofxSplat::draw(){
#if OFXSPLAT_USE_COMPUTE
	if (positions.empty() || !computeReady) return;
#else
	if (positions.empty()) return;
#endif

	// Render with the active camera (orbit camera by default, or a camera set with setCamera)
	ofCamera& camera = *activeCam;

	camera.begin();

	ofDisableDepthTest();
	glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
	glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);

	// Model matrix: rotate 180 deg around X to convert from COLMAP (Y-down) to OF (Y-up)
	const glm::mat4 model = flipY
		? glm::rotate(glm::mat4(1.0f), glm::pi<float>(), glm::vec3(1, 0, 0))
		: glm::mat4(1.0f);
	const glm::mat4 view = camera.getModelViewMatrix() * model;

	// Focal length in pixels. getFov() is the VERTICAL field of view,
	// and pixels are square, so fx == fy (both derived from the height).
	const float fov = camera.getFov();
	const glm::vec2 viewportSize(ofGetViewportWidth(), ofGetViewportHeight());
	const float focal = viewportSize.y / (2.0f * tan(ofDegToRad(fov) / 2.0f));

	// Camera position in model space (used for view-dependent SH color)
	const glm::vec3 camLocal = glm::vec3(glm::inverse(model) * glm::vec4(camera.getPosition(), 1.0f));

#if OFXSPLAT_USE_COMPUTE
	// (1) cull + (2) project + (3) radix sort on the GPU, for exactly this frame's camera
	runGpuSort(view, camera.getProjectionMatrix(), camLocal, focal, viewportSize);

	// Front-to-back blending (same as the WebGL version)
	glEnable(GL_BLEND);
	glBlendFuncSeparate(
		GL_ONE_MINUS_DST_ALPHA,
		GL_ONE,
		GL_ONE_MINUS_DST_ALPHA,
		GL_ONE);
	glBlendEquationSeparate(GL_FUNC_ADD, GL_FUNC_ADD);

	// The vertex shader only reads the projected data, so it needs no uniforms
	shader.begin();

	// (4) draw the visible splats in sorted order
	drawSorted();
#else
	// ---- Depth sort on the worker thread (only when the view changes) ----
	const glm::mat4 projView = camera.getProjectionMatrix() * view;
	bool gotNewOrder = false;
	{
		std::lock_guard<std::mutex> lock(sortMutex);
		if (!hasLastRequest || projView != lastProjView || reverseSort != lastReverse) {
			reqProjView = projView;
			reqReverse = reverseSort;
			sortRequested = true;
			sortCv.notify_one();

			lastProjView = projView;
			lastReverse = reverseSort;
			hasLastRequest = true;
		}
		if (sortResultReady) {
			sortedIdx.swap(sortResult);
			sortResultReady = false;
			gotNewOrder = true;
		}
	}
	if (gotNewOrder) {
		sortBuffer.updateData(0, sortedIdx);
	}

	// Front-to-back blending (same as the WebGL version)
	glEnable(GL_BLEND);
	glBlendFuncSeparate(
		GL_ONE_MINUS_DST_ALPHA,
		GL_ONE,
		GL_ONE_MINUS_DST_ALPHA,
		GL_ONE);
	glBlendEquationSeparate(GL_FUNC_ADD, GL_FUNC_ADD);

	// The vertex shader projects each splat and evaluates its color
	shader.begin();

	shader.setUniformMatrix4f("view", view);
	shader.setUniformMatrix4f("projection", camera.getProjectionMatrix());
	shader.setUniformTexture("splatGeom", geomTex, 0);
	shader.setUniformTexture("splatSH", shTex, 1);
	shader.setUniform2f("focal", focal, focal);
	shader.setUniform2f("viewport", viewportSize.x, viewportSize.y);
	shader.setUniform3f("cam_pos", camLocal);

	shader.setUniform3f("tint", tint.r, tint.g, tint.b);
	shader.setUniform1f("brightness",  brightness);
	shader.setUniform1f("contrast",    contrast);
	shader.setUniform1f("saturation",  saturation);
	shader.setUniform1f("temperature", temperature);
	shader.setUniform1f("alphaScale",  alphaScale);
	shader.setUniform1i("antiAliased", antiAliased ? 1 : 0);
	shader.setUniform1f("splatScale", splatScale);
	shader.setUniform1f("maxSplatSize", maxSplatSize * fitRadius);
	shader.setUniform1i("legacyShOrder", legacyShOrder ? 1 : 0);

	// One quad per splat in the current sorted order
	quadVbo.drawInstanced(GL_TRIANGLE_STRIP, 0, 4, (int)positions.size());

#endif

	shader.end();

	camera.end();

	// Composite the background behind the splats.
	// With front-to-back blending, dst alpha holds the accumulated coverage,
	// so the background is added only where splats are not opaque.
	ofPushStyle();
	ofSetColor(bgColor);
	glBlendFuncSeparate(GL_ONE_MINUS_DST_ALPHA, GL_ONE,
	                    GL_ONE_MINUS_DST_ALPHA, GL_ONE);
	ofDrawRectangle(0, 0, ofGetWidth(), ofGetHeight());
	ofPopStyle();
	ofEnableAlphaBlending();   // restore OF's default blend mode
}

//--------------------------------------------------------------
ofxSplat::~ofxSplat(){
#if !OFXSPLAT_USE_COMPUTE
	stopSortThread();
#endif
}

#if OFXSPLAT_USE_COMPUTE
//--------------------------------------------------------------
bool ofxSplat::loadComputeShaders(){
	auto loadCompute = [](ofShader& s, const std::string& file) {
		const std::string path = kShaderPath + file;
		if (!s.setupShaderFromFile(GL_COMPUTE_SHADER, path) || !s.linkProgram()) {
			std::cerr << "ofxSplat: failed to load compute shader " << ofToDataPath(path, true) << endl;
			return false;
		}
		return true;
	};

	return loadCompute(projectShader,    "splat_project.comp")
	    && loadCompute(histShader,       "splat_radix_hist.comp")
	    && loadCompute(scanBlocksShader, "splat_radix_scan_blocks.comp")
	    && loadCompute(scanDigitsShader, "splat_radix_scan_digits.comp")
	    && loadCompute(scatterShader,    "splat_radix_scatter.comp");
}

//--------------------------------------------------------------
// (1) Culling + (2) projection, then (3) radix sort. The result (slots of the
// visible splats sorted by depth) ends up in valsA, the projected data in
// projectedBuffer, and drawCmdBuffer.instanceCount = visible count.
//--------------------------------------------------------------
void ofxSplat::runGpuSort(const glm::mat4& view, const glm::mat4& projection,
                          const glm::vec3& camLocal, float focal, const glm::vec2& viewportSize){
	const GLuint numSplats = (GLuint)positions.size();

	// Reset the indirect draw command (4 vertices, 0 instances)
	const GLuint cmd[4] = { 4, 0, 0, 0 };
	drawCmdBuffer.updateData(0, sizeof(cmd), cmd);

	// ---- (1) Cull + (2) project: visible splats -> keysA / valsA / projectedBuffer ----
	geomBuffer.bindBase(GL_SHADER_STORAGE_BUFFER, 0);
	keysA.bindBase(GL_SHADER_STORAGE_BUFFER, 1);
	valsA.bindBase(GL_SHADER_STORAGE_BUFFER, 2);
	drawCmdBuffer.bindBase(GL_SHADER_STORAGE_BUFFER, 5);
	histBuffer.bindBase(GL_SHADER_STORAGE_BUFFER, 6);
	digitBuffer.bindBase(GL_SHADER_STORAGE_BUFFER, 7);
	shBuffer.bindBase(GL_SHADER_STORAGE_BUFFER, 9);
	projectedBuffer.bindBase(GL_SHADER_STORAGE_BUFFER, 10);

	projectShader.begin();
	projectShader.setUniformMatrix4f("view", view);
	projectShader.setUniformMatrix4f("projection", projection);
	projectShader.setUniform2f("focal", focal, focal);
	projectShader.setUniform2f("viewport", viewportSize.x, viewportSize.y);
	projectShader.setUniform3f("cam_pos", camLocal);
	projectShader.setUniform1f("scaler", kPositionScale);
	projectShader.setUniform1i("numSplats", (int)numSplats);

	projectShader.setUniform3f("tint", tint.r, tint.g, tint.b);
	projectShader.setUniform1f("brightness",  brightness);
	projectShader.setUniform1f("contrast",    contrast);
	projectShader.setUniform1f("saturation",  saturation);
	projectShader.setUniform1f("temperature", temperature);
	projectShader.setUniform1f("alphaScale",  alphaScale);

	projectShader.setUniform1f("splatScale", splatScale);
	projectShader.setUniform1f("maxSplatSize", maxSplatSize * fitRadius);
	projectShader.setUniform1i("antiAliased", antiAliased ? 1 : 0);
	projectShader.setUniform1i("legacyShOrder", legacyShOrder ? 1 : 0);
	projectShader.setUniform1i("reverseSort", reverseSort ? 1 : 0);

	projectShader.dispatchCompute(std::min((numSplats + 255) / 256, kMaxGroups), 1, 1);
	projectShader.end();
	glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);

	// ---- (3) Radix sort: 4 passes of 8 bits, ping-pong A -> B -> A -> B -> A ----
	ofBufferObject* keysIn  = &keysA;
	ofBufferObject* valsIn  = &valsA;
	ofBufferObject* keysOut = &keysB;
	ofBufferObject* valsOut = &valsB;

	for (int pass = 0; pass < 4; ++pass) {
		const int shift = pass * 8;

		keysIn->bindBase(GL_SHADER_STORAGE_BUFFER, 1);
		valsIn->bindBase(GL_SHADER_STORAGE_BUFFER, 2);
		keysOut->bindBase(GL_SHADER_STORAGE_BUFFER, 3);
		valsOut->bindBase(GL_SHADER_STORAGE_BUFFER, 4);

		// (3a) per-block histogram
		histShader.begin();
		histShader.setUniform1i("shift", shift);
		histShader.setUniform1i("numBlocks", (int)numSortBlocks);
		histShader.dispatchCompute(numSortBlocks, 1, 1);
		histShader.end();
		glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);

		// (3b) scan over blocks for each digit
		scanBlocksShader.begin();
		scanBlocksShader.setUniform1i("numBlocks", (int)numSortBlocks);
		scanBlocksShader.dispatchCompute(256, 1, 1);
		scanBlocksShader.end();
		glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);

		// (3c) scan over digits
		scanDigitsShader.begin();
		scanDigitsShader.dispatchCompute(1, 1, 1);
		scanDigitsShader.end();
		glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);

		// (3d) stable scatter
		scatterShader.begin();
		scatterShader.setUniform1i("shift", shift);
		scatterShader.setUniform1i("numBlocks", (int)numSortBlocks);
		scatterShader.dispatchCompute(numSortBlocks, 1, 1);
		scatterShader.end();
		glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);

		std::swap(keysIn, keysOut);
		std::swap(valsIn, valsOut);
	}
	// After 4 passes the sorted data is back in keysA / valsA

	// Make the results visible to the vertex shader and to the indirect draw command
	glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT | GL_COMMAND_BARRIER_BIT);
}

//--------------------------------------------------------------
// (4) Draw one quad per visible splat in sorted order (shader must be bound)
//--------------------------------------------------------------
void ofxSplat::drawSorted(){
	valsA.bindBase(GL_SHADER_STORAGE_BUFFER, 8);              // sortedIdx[] in vert.glsl
	projectedBuffer.bindBase(GL_SHADER_STORAGE_BUFFER, 10);   // projected[] in vert.glsl

	drawCmdBuffer.bind(GL_DRAW_INDIRECT_BUFFER);
	quadVbo.bind();
	glDrawArraysIndirect(GL_TRIANGLE_STRIP, nullptr);
	quadVbo.unbind();
	drawCmdBuffer.unbind(GL_DRAW_INDIRECT_BUFFER);
}

#else   // !OFXSPLAT_USE_COMPUTE

//--------------------------------------------------------------
void ofxSplat::startSortThread(){
	stopSortThread();
	{
		std::lock_guard<std::mutex> lock(sortMutex);
		sortExit = false;
		sortRequested = false;
		sortResultReady = false;
		sortResult.assign(positions.size(), 0.0f);
	}
	sortThread = std::thread(&ofxSplat::sortThreadFunc, this);
}

//--------------------------------------------------------------
void ofxSplat::stopSortThread(){
	if (!sortThread.joinable()) return;
	{
		std::lock_guard<std::mutex> lock(sortMutex);
		sortExit = true;
	}
	sortCv.notify_one();
	sortThread.join();
}

//--------------------------------------------------------------
void ofxSplat::sortThreadFunc(){
	while (true) {
		glm::mat4 projview;
		bool reverse;
		{
			std::unique_lock<std::mutex> lock(sortMutex);
			sortCv.wait(lock, [this] { return sortRequested || sortExit; });
			if (sortExit) break;
			projview = reqProjView;
			reverse = reqReverse;
			sortRequested = false;
		}

		// Heavy work without holding the lock
		computeSort(projview, reverse, sortWork, workerScratch);

		{
			std::lock_guard<std::mutex> lock(sortMutex);
			sortResult.swap(sortWork);
			sortResultReady = true;
		}
	}
}

//--------------------------------------------------------------
// 16-bit counting sort by view distance (log-scaled buckets), front to back
// (or back to front if reverse). Writes the splat index for each draw position.
//--------------------------------------------------------------
void ofxSplat::computeSort(const glm::mat4& projview, bool reverse, std::vector<float>& out, SortScratch& scratch){
	std::vector<float>& depthKeys  = scratch.depthKeys;
	std::vector<int32_t>& depths   = scratch.depths;
	std::vector<uint32_t>& counts  = scratch.counts;
	std::vector<uint32_t>& starts  = scratch.starts;

	const size_t numSplats = positions.size();
	const float s = kPositionScale;
	constexpr int kBuckets = 256 * 256;

	depthKeys.resize(numSplats);
	depths.resize(numSplats);
	out.resize(numSplats);

	// Distance along the view direction = clip-space w (row 3 of projview).
	// Splats behind the camera (w <= 0) are excluded from the range.
	float minW =  std::numeric_limits<float>::max();
	float maxW = 0.0f;
	for (size_t i = 0; i < numSplats; i++) {
		const glm::vec3& p = positions[i];
		const float w = projview[0][3] * p.x * s +
		                projview[1][3] * p.y * s +
		                projview[2][3] * p.z * s +
		                projview[3][3];
		depthKeys[i] = w;
		if (w > 0.0f && std::isfinite(w)) {
			minW = std::min(minW, w);
			maxW = std::max(maxW, w);
		}
	}

	// Logarithmic buckets: fine near the camera, coarse far away
	const bool anyInFront = maxW > 0.0f;
	const double logMin = anyInFront ? std::log((double)std::max(minW, 1e-6f)) : 0.0;
	const double logMax = anyInFront ? std::log((double)std::max(maxW, 1e-6f)) : 1.0;
	const double logRange = logMax - logMin;
	const double scale = (logRange > 0.0) ? ((kBuckets - 2) / logRange) : 0.0;

	counts.assign(kBuckets, 0);
	for (size_t i = 0; i < numSplats; i++) {
		const float w = depthKeys[i];
		int32_t nd;
		if (w > 0.0f && std::isfinite(w)) {
			nd = (int32_t)(((double)std::log(w) - logMin) * scale);
			nd = std::max(0, std::min(nd, kBuckets - 2));
		} else {
			nd = kBuckets - 1;   // behind the camera (culled in the shader): put last
		}
		depths[i] = nd;
		counts[nd]++;
	}

	starts.resize(kBuckets);
	uint32_t total = 0;
	for (int i = 0; i < kBuckets; i++) {
		starts[i] = total;
		total += counts[i];
	}

	for (size_t i = 0; i < numSplats; i++) {
		uint32_t pos = starts[depths[i]]++;
		if (reverse) pos = (uint32_t)(numSplats - 1 - pos);   // far-to-near
		out[pos] = (float)i;
	}
}

#endif  // OFXSPLAT_USE_COMPUTE
