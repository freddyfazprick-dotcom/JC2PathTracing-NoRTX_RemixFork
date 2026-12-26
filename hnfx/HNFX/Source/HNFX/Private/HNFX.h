#pragma once

#include "Engine.h"

DECLARE_LOG_CATEGORY_EXTERN(LogHNFX, Log, All);

struct HnfxWorld;

/** What the module knows about HnfxRender.cpp, so that no DirectX or Windows header is needed here. Lengths in metres. */
struct FHnfxView
{
	float View[16];
	float Proj[16];
	void* Depth;
	int32 X, Y, W, H;
	int32 Mode;
	int32 Divide;
};

/** Any thread. */
HnfxWorld* HnfxNewWorld();
bool HnfxAddMesh(HnfxWorld* World, TArray<float>& Corners);
void HnfxFinishWorld(HnfxWorld* World);
FString HnfxDescribe(const HnfxWorld* World);
void HnfxFreeWorld(HnfxWorld* World);

/** A worker thread; false: Error says why. */
bool HnfxCompileShaders(FString& Error);

/** Render thread. Draw gives an empty text if all went well. */
bool HnfxSetWorld(void* D3D11Device, const HnfxWorld* World, FString& Error);
void HnfxDropWorld();
FString HnfxDraw(void* D3D11Device, const FHnfxView& View);
float HnfxAgreement();
float HnfxGpuMs();
void HnfxShutdown();
