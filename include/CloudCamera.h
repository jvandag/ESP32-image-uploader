#pragma once

class SpiLink;

void startCloudCamera();
void serviceCloudCamera(SpiLink& link, bool spiReady);
bool cloudCameraBusy();
