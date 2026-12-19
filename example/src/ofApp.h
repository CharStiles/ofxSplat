#pragma once

#include "ofMain.h"
#include "ofxSplat.h"


class ofApp : public ofBaseApp {
public:
	void setup() override;
	void update() override;
	void draw() override;

private:
	ofxSplat splat;
};
