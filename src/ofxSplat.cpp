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

	// Projected data per visible splat: 2 uvec4 = 32 bytes
	constexpr int kProjectedBytesPerSplat = 32;

	// Must match 'scaler' in vert.glsl
	constexpr float kPositionScale = 300.0f;

	// GPU radix sort: one block = 256 threads x 16 elements (must match the .comp files)
	constexpr GLuint kSortBlockSize = 256 * 16;

	// Cap for compute dispatch sizes (the cull pass uses a grid-stride loop)
	constexpr GLuint kMaxGroups = 65535;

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
	positions.clear();

	// GPU culling / sorting needs OpenGL 4.3 (compute shaders)
	GLint glMajor = 0, glMinor = 0;
	glGetIntegerv(GL_MAJOR_VERSION, &glMajor);
	glGetIntegerv(GL_MINOR_VERSION, &glMinor);
	if (glMajor < 4 || (glMajor == 4 && glMinor < 3)) {
		std::cerr << "ofxSplat: OpenGL 4.3+ is required (current " << glMajor << "." << glMinor
		          << "). Use settings.setGLVersion(4, 3) in main.cpp." << endl;
		return;
	}
	if (!computeReady) {
		computeReady = loadComputeShaders();
		if (!computeReady) return;
	}

	if (!shader.load(kShaderPath + "vert.glsl", kShaderPath + "frag.glsl")) {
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

	// Pass 3: hardware limit (largest SSBO; the SH buffer is the biggest per splat)
	GLint64 maxSsboBytes = 0;
	glGetInteger64v(GL_MAX_SHADER_STORAGE_BLOCK_SIZE, &maxSsboBytes);
	const size_t hwLimit = (size_t)maxSsboBytes / (kShUintsPerSplat * sizeof(uint32_t));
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
	if (positions.empty() || !computeReady) return;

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
