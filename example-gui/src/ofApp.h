#pragma once

#include "ofMain.h"
#include "ofxSplat.h"
#include "ofxImGui.h"
#include "WalkCamera.h"

class ofApp : public ofBaseApp {
public:
	void setup() override;
	void update() override;
	void draw() override;
	void keyPressed(int key) override;
	void dragEvent(ofDragInfo dragInfo) override;
	void mouseScrolled(int x, int y, float scrollX, float scrollY) override;

private:
	ofxSplat splat;

	// ---- GUI ----
	ofxImGui::Gui gui;
	bool showGui = true;
	void drawGui();

	// ---- Camera ----
	enum { CAMERA_ORBIT = 0, CAMERA_WALK = 1 };
	int cameraMode = CAMERA_ORBIT;
	WalkCamera walkCam;
	static constexpr float kWalkSpeedMin = 100.0f;
	static constexpr float kWalkSpeedMax = 1000.0f;
	float fov = 60.0f;          // vertical field of view in degrees (both cameras)
	void setCameraMode(int mode);
	void resetView();

	// ---- Loading ----
	// Loading is deferred by one frame so the "Loading..." message can be shown first
	std::string pendingPath;
	int pendingFrames = 0;
	std::string loadedName;
	std::string statusMessage;
	int maxSplats = 0;          // 0 = no limit
	float minOpacity = 0.0f;
	void requestLoad(const std::string& path);
	void openLoadDialog();

	// ---- Settings ----
	const std::string settingsFile = "settings.json";
	void saveSettings();
	void loadSettings();
	void resetColor();
};
