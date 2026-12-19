#pragma once

#include "ofMain.h"

// First-person camera for walking through a scene.
//  - W / A / S / D : move forward / left / back / right
//  - Q / E         : move down / up
//  - Shift         : move faster
//  - Left drag     : look around
class WalkCamera : public ofCamera {
public:
	float speed = 500.0f;         // movement speed in world units per second
	float fastMultiplier = 4.0f;  // speed multiplier while Shift is held
	float sensitivity = 0.15f;    // mouse look in degrees per pixel

	// Copy position and view direction from another node (e.g. the orbit camera)
	void startFrom(const ofNode& node);

	// Call every frame. Set the flags when the GUI is using the mouse / keyboard.
	void update(bool mouseBlocked, bool keyboardBlocked);

private:
	float yaw = 0.0f;     // degrees around the world Y axis
	float pitch = 0.0f;   // degrees up / down
	glm::vec2 lastMouse;
	bool dragging = false;

	void applyOrientation();
	static bool isKeyDown(char lower);
};
