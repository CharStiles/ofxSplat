#include "WalkCamera.h"

//--------------------------------------------------------------
void WalkCamera::startFrom(const ofNode & node) {
	setGlobalPosition(node.getGlobalPosition());

	// Derive yaw / pitch from the view direction (camera looks down -Z)
	const glm::vec3 f = glm::normalize(node.getLookAtDir());
	yaw = glm::degrees(std::atan2(-f.x, -f.z));
	pitch = glm::degrees(std::asin(glm::clamp(f.y, -1.0f, 1.0f)));
	applyOrientation();

	dragging = false;
}

//--------------------------------------------------------------
void WalkCamera::update(bool mouseBlocked, bool keyboardBlocked) {
	// Clamp the time step so a slow frame (e.g. while loading) doesn't jump far
	const float dt = std::min((float)ofGetLastFrameTime(), 0.1f);

	// ---- Mouse look (left drag) ----
	const glm::vec2 mouse(ofGetMouseX(), ofGetMouseY());
	if (!mouseBlocked && ofGetMousePressed(OF_MOUSE_BUTTON_LEFT)) {
		if (dragging) {
			const glm::vec2 d = mouse - lastMouse;
			yaw -= d.x * sensitivity;
			pitch -= d.y * sensitivity;
			pitch = glm::clamp(pitch, -89.0f, 89.0f);
			applyOrientation();
		}
		dragging = true;
	} else {
		dragging = false;
	}
	lastMouse = mouse;

	// ---- Keyboard movement ----
	if (keyboardBlocked) return;

	const glm::vec3 forward = getLookAtDir();
	const glm::vec3 right = getSideDir();
	const glm::vec3 up(0.0f, 1.0f, 0.0f);

	glm::vec3 dir(0.0f);
	if (isKeyDown('w')) dir += forward;
	if (isKeyDown('s')) dir -= forward;
	if (isKeyDown('d')) dir += right;
	if (isKeyDown('a')) dir -= right;
	if (isKeyDown('e')) dir += up;
	if (isKeyDown('q')) dir -= up;

	if (glm::length(dir) > 0.0f) {
		const float s = speed * (ofGetKeyPressed(OF_KEY_SHIFT) ? fastMultiplier : 1.0f);
		move(glm::normalize(dir) * s * dt); // ofNode::move
	}
}

//--------------------------------------------------------------
void WalkCamera::applyOrientation() {
	// Yaw around the world Y axis, then pitch around the local X axis (no roll)
	const glm::quat qYaw = glm::angleAxis(glm::radians(yaw), glm::vec3(0, 1, 0));
	const glm::quat qPitch = glm::angleAxis(glm::radians(pitch), glm::vec3(1, 0, 0));
	setGlobalOrientation(qYaw * qPitch);
}

//--------------------------------------------------------------
bool WalkCamera::isKeyDown(char lower) {
	// Check both cases so movement keeps working while Shift is held
	return ofGetKeyPressed(lower) || ofGetKeyPressed(lower - 'a' + 'A');
}
