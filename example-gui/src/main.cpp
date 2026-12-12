#include "ofMain.h"
#include "ofApp.h"

int main() {
	// ofxSplat needs OpenGL 4.3+ (compute shaders, SSBOs, indirect drawing)
	ofGLWindowSettings settings;
	settings.setGLVersion(4, 3);
	settings.setSize(1600, 900);
	settings.windowMode = OF_WINDOW;

	auto window = ofCreateWindow(settings);
	ofRunApp(window, std::make_shared<ofApp>());
	ofRunMainLoop();
}
