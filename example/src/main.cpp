#include "ofMain.h"
#include "ofApp.h"

//========================================================================
int main() {
	ofGLWindowSettings settings;

#ifdef TARGET_OSX
	// macOS supports OpenGL 4.1 at most: ofxSplat uses its CPU sort path
	settings.setGLVersion(4, 1);
#else
	// Windows / Linux: OpenGL 4.3 for the compute shader path (GPU culling, projection, sort)
	settings.setGLVersion(4, 3);
#endif

	settings.setSize(1600, 900);
	settings.windowMode = OF_WINDOW;

	auto window = ofCreateWindow(settings);
	ofRunApp(window, std::make_shared<ofApp>());
	ofRunMainLoop();
}
