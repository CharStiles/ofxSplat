#include "ofApp.h"

//--------------------------------------------------------------
void ofApp::setup() {
	ofSetFrameRate(60);

	splat.fitDistance = 1.0f;

	gui.setup();
	loadSettings();

	// No PLY file is loaded by default. Use "Load PLY..." or drag & drop a file.
	statusMessage = "No PLY loaded";
}

//--------------------------------------------------------------
void ofApp::update() {
	// Deferred load: wait one frame so the "Loading..." message is drawn first
	if (!pendingPath.empty()) {
		if (pendingFrames > 0) {
			pendingFrames--;
		} else {
			const std::string path = pendingPath;
			pendingPath.clear();

			const float t0 = ofGetElapsedTimef();
			splat.setup(path, (size_t)maxSplats, minOpacity);
			const float sec = ofGetElapsedTimef() - t0;

			if (splat.isLoaded()) {
				setCameraMode(cameraMode);   // re-apply (walk camera starts from the fitted view)

				loadedName = ofFilePath::getFileName(path);
				statusMessage = "Loaded " + ofToString(splat.getNumSplats()) + " splats in "
				              + ofToString(sec, 1) + " s";
			} else {
				loadedName.clear();
				statusMessage = "Failed to load " + ofFilePath::getFileName(path);
			}
		}
	}

	// ---- Camera control ----
	const bool overGui = showGui && ImGui::GetIO().WantCaptureMouse;
	const bool typing  = showGui && ImGui::GetIO().WantCaptureKeyboard;

	// Field of view (shared by both cameras)
	splat.cam.setFov(fov);
	walkCam.setFov(fov);

	if (cameraMode == CAMERA_ORBIT) {
		// Don't rotate the orbit camera while interacting with the GUI
		if (overGui && splat.cam.getMouseInputEnabled()) {
			splat.cam.disableMouseInput();
		} else if (!overGui && !splat.cam.getMouseInputEnabled() && !ofGetMousePressed()) {
			splat.cam.enableMouseInput();
		}
	} else {
		walkCam.update(overGui, typing);
	}

	splat.update();
}

//--------------------------------------------------------------
void ofApp::draw() {
	if (splat.isLoaded()) {
		// splat.draw() clears the screen, so draw it first
		splat.draw();
	} else {
		ofBackground(ofColor(splat.bgColor));
		ofDrawBitmapStringHighlight("Drag & drop a .ply file, or use \"Load PLY...\"",
			ofGetWidth() / 2 - 200, ofGetHeight() / 2);
	}

	if (!pendingPath.empty()) {
		ofDrawBitmapStringHighlight("Loading " + ofFilePath::getFileName(pendingPath) + " ...",
			ofGetWidth() / 2 - 120, ofGetHeight() / 2 + 30);
	}

	if (showGui) {
		drawGui();
	}
}

//--------------------------------------------------------------
void ofApp::drawGui() {
	gui.begin();

	ImGui::SetNextWindowPos(ImVec2(10, 10), ImGuiCond_FirstUseEver);
	ImGui::SetNextWindowSize(ImVec2(320, 0), ImGuiCond_FirstUseEver);
	ImGui::Begin("ofxSplat");

	// ---- File ----
	if (ImGui::CollapsingHeader("File", ImGuiTreeNodeFlags_DefaultOpen)) {
		ImGui::InputInt("max splats", &maxSplats, 100000, 1000000);
		maxSplats = std::max(0, maxSplats);
		ImGui::SameLine();
		ImGui::TextDisabled("(0 = all)");
		ImGui::SliderFloat("min opacity", &minOpacity, 0.0f, 0.2f, "%.3f");
		ImGui::SliderFloat("fit distance", &splat.fitDistance, 0.2f, 5.0f);

		// Hide the button while loading (BeginDisabled is not available in older ImGui)
		if (pendingPath.empty()) {
			if (ImGui::Button("Load PLY...")) {
				openLoadDialog();
			}
		} else {
			ImGui::TextDisabled("Loading...");
		}

		ImGui::TextWrapped("%s", loadedName.empty() ? "(none)" : loadedName.c_str());
		ImGui::TextDisabled("%s", statusMessage.c_str());
	}

	// ---- Color ----
	if (ImGui::CollapsingHeader("Color", ImGuiTreeNodeFlags_DefaultOpen)) {
		ImGui::ColorEdit3("tint", &splat.tint.r);
		ImGui::SliderFloat("brightness", &splat.brightness, -1.0f, 1.0f);
		ImGui::SliderFloat("contrast", &splat.contrast, 0.0f, 3.0f);
		ImGui::SliderFloat("saturation", &splat.saturation, 0.0f, 3.0f);
		ImGui::SliderFloat("temperature", &splat.temperature, -0.5f, 0.5f);
		ImGui::SliderFloat("alpha", &splat.alphaScale, 0.0f, 3.0f);
		if (ImGui::Button("Reset color")) {
			resetColor();
		}
	}

	// ---- View ----
	if (ImGui::CollapsingHeader("View", ImGuiTreeNodeFlags_DefaultOpen)) {
		ImGui::ColorEdit3("background", &splat.bgColor.r);
		ImGui::Checkbox("flip Y", &splat.flipY);
		ImGui::SliderFloat("splat scale", &splat.splatScale, 0.1f, 5.0f);
		ImGui::SliderFloat("max splat size", &splat.maxSplatSize, 0.0f, 0.1f, "%.4f");
		ImGui::SameLine();
		ImGui::TextDisabled("(0 = off)");
	}

	// ---- Camera ----
	if (ImGui::CollapsingHeader("Camera", ImGuiTreeNodeFlags_DefaultOpen)) {
		int mode = cameraMode;
		if (ImGui::Combo("mode", &mode, "Orbit\0Walk\0")) {
			setCameraMode(mode);
		}
		ImGui::SliderFloat("FOV", &fov, 20.0f, 120.0f, "%.0f deg");
		if (cameraMode == CAMERA_WALK) {
			ImGui::SliderFloat("walk speed", &walkCam.speed, kWalkSpeedMin, kWalkSpeedMax, "%.0f");
			ImGui::SliderFloat("look sensitivity", &walkCam.sensitivity, 0.02f, 0.5f);
			ImGui::TextDisabled("WASD move, Q/E down/up, Shift fast");
			ImGui::TextDisabled("Left drag: look, wheel: speed");
		} else {
			ImGui::TextDisabled("Left drag: rotate, right drag / wheel: zoom");
		}
		if (ImGui::Button("Reset view")) {
			resetView();
		}
		ImGui::SameLine();
		ImGui::TextDisabled("[c] switch mode");
	}

	// ---- Debug ----
	if (ImGui::CollapsingHeader("Debug")) {
		ImGui::Checkbox("legacy SH order", &splat.legacyShOrder);
		ImGui::Checkbox("reverse sort", &splat.reverseSort);
		ImGui::Checkbox("anti-aliased", &splat.antiAliased);
		ImGui::SameLine();
		ImGui::TextDisabled("(auto-detected on load)");
	}

	// ---- Settings ----
	ImGui::Separator();
	if (ImGui::Button("Save settings")) saveSettings();
	ImGui::SameLine();
	if (ImGui::Button("Load settings")) loadSettings();

	ImGui::Text("fps: %.1f   [g] GUI  [o] open  [c] camera", ofGetFrameRate());

	ImGui::End();

	gui.end();
	// If your ofxImGui version requires an explicit render call, uncomment:
	// gui.draw();
}

//--------------------------------------------------------------
void ofApp::keyPressed(int key) {
	// Ignore shortcuts while typing into a GUI field
	if (ImGui::GetIO().WantCaptureKeyboard) return;

	if (key == 'g') showGui = !showGui;
	if (key == 'o') openLoadDialog();
	if (key == 'c') setCameraMode(cameraMode == CAMERA_ORBIT ? CAMERA_WALK : CAMERA_ORBIT);

	// 's' is used for walking, so the save shortcut only works in orbit mode
	if (key == 's' && cameraMode == CAMERA_ORBIT) saveSettings();
}

//--------------------------------------------------------------
void ofApp::mouseScrolled(int x, int y, float scrollX, float scrollY) {
	// In walk mode the wheel changes the walk speed
	if (cameraMode == CAMERA_WALK && !(showGui && ImGui::GetIO().WantCaptureMouse)) {
		walkCam.speed *= std::pow(1.2f, scrollY);
		walkCam.speed = ofClamp(walkCam.speed, kWalkSpeedMin, kWalkSpeedMax);
	}
}

//--------------------------------------------------------------
void ofApp::setCameraMode(int mode) {
	cameraMode = (mode == CAMERA_WALK) ? CAMERA_WALK : CAMERA_ORBIT;

	if (cameraMode == CAMERA_WALK) {
		// Start walking from where the orbit camera is looking
		walkCam.startFrom(splat.cam);
		walkCam.setFov(fov);
		walkCam.setNearClip(splat.getFitRadius() * 0.0005f);
		walkCam.setFarClip(splat.getFitRadius() * 100.0f);
		splat.cam.disableMouseInput();
		splat.setCamera(&walkCam);
	} else {
		splat.setCamera(nullptr);   // back to the built-in orbit camera
		splat.cam.enableMouseInput();
	}
}

//--------------------------------------------------------------
void ofApp::resetView() {
	splat.fitCamera();
	if (cameraMode == CAMERA_WALK) {
		walkCam.startFrom(splat.cam);
	}
}

//--------------------------------------------------------------
void ofApp::dragEvent(ofDragInfo dragInfo) {
	// In OF 0.12, dragInfo.files is a vector of std::filesystem::path
	for (const auto& f : dragInfo.files) {
		const std::string path = f.string();
		if (ofToLower(ofFilePath::getFileExt(path)) == "ply") {
			requestLoad(path);
			break;
		}
	}
}

//--------------------------------------------------------------
void ofApp::openLoadDialog() {
	if (!pendingPath.empty()) return;

	ofFileDialogResult result = ofSystemLoadDialog("Load PLY", false);
	if (!result.bSuccess) return;

	if (ofToLower(ofFilePath::getFileExt(result.getPath())) != "ply") {
		statusMessage = "Not a .ply file: " + result.getName();
		return;
	}
	requestLoad(result.getPath());
}

//--------------------------------------------------------------
void ofApp::requestLoad(const std::string& path) {
	if (!pendingPath.empty()) return;
	pendingPath = path;
	pendingFrames = 1;   // draw one frame with the "Loading..." message first
	statusMessage = "Loading...";
}

//--------------------------------------------------------------
void ofApp::resetColor() {
	splat.tint        = ofFloatColor(1.0f, 1.0f, 1.0f);
	splat.brightness  = 0.0f;
	splat.contrast    = 1.0f;
	splat.saturation  = 1.0f;
	splat.temperature = 0.0f;
	splat.alphaScale  = 1.0f;
}

//--------------------------------------------------------------
void ofApp::saveSettings() {
	ofJson j;
	j["tint"]        = { splat.tint.r, splat.tint.g, splat.tint.b };
	j["brightness"]  = splat.brightness;
	j["contrast"]    = splat.contrast;
	j["saturation"]  = splat.saturation;
	j["temperature"] = splat.temperature;
	j["alpha"]       = splat.alphaScale;
	j["background"]  = { splat.bgColor.r, splat.bgColor.g, splat.bgColor.b };
	j["flipY"]       = splat.flipY;
	j["splatScale"]  = splat.splatScale;
	j["maxSplatSize"] = splat.maxSplatSize;
	j["reverseSort"] = splat.reverseSort;
	j["fitDistance"] = splat.fitDistance;
	j["maxSplats"]   = maxSplats;
	j["minOpacity"]  = minOpacity;
	j["cameraMode"]  = cameraMode;
	j["fov"]         = fov;
	j["walkSpeed"]   = walkCam.speed;

	if (ofSavePrettyJson(settingsFile, j)) {
		statusMessage = "Settings saved";
	}
}

//--------------------------------------------------------------
void ofApp::loadSettings() {
	if (!ofFile::doesFileExist(settingsFile)) return;

	const ofJson j = ofLoadJson(settingsFile);
	try {
		if (j.contains("tint")) {
			splat.tint = ofFloatColor(j["tint"][0], j["tint"][1], j["tint"][2]);
		}
		splat.brightness  = j.value("brightness",  splat.brightness);
		splat.contrast    = j.value("contrast",    splat.contrast);
		splat.saturation  = j.value("saturation",  splat.saturation);
		splat.temperature = j.value("temperature", splat.temperature);
		splat.alphaScale  = j.value("alpha",       splat.alphaScale);
		if (j.contains("background")) {
			splat.bgColor = ofFloatColor(j["background"][0], j["background"][1], j["background"][2]);
		}
		splat.flipY       = j.value("flipY",       splat.flipY);
		splat.splatScale  = j.value("splatScale",  splat.splatScale);
		splat.maxSplatSize = j.value("maxSplatSize", splat.maxSplatSize);
		splat.reverseSort = j.value("reverseSort", splat.reverseSort);
		splat.fitDistance = j.value("fitDistance", splat.fitDistance);
		maxSplats         = j.value("maxSplats",   maxSplats);
		minOpacity        = j.value("minOpacity",  minOpacity);
		fov               = j.value("fov",         fov);
		walkCam.speed     = ofClamp(j.value("walkSpeed", walkCam.speed), kWalkSpeedMin, kWalkSpeedMax);
		setCameraMode(j.value("cameraMode", cameraMode));
	} catch (const std::exception& e) {
		std::cerr << "ofApp: failed to read " << settingsFile << ": " << e.what() << endl;
	}
}
