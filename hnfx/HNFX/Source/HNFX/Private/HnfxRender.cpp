// The only file that sees both Unreal and DirectX.

#include "HNFX.h"

#include "AllowWindowsPlatformTypes.h"
#pragma warning(push)
#pragma warning(disable: 4005 4100 4189 4191 4244 4245 4267 4305 4456 4457 4458 4459 4505 4701 4702 4706 4996)
#include "HnfxD3D.h"
#pragma warning(pop)
#include "HideWindowsPlatformTypes.h"

#pragma warning(disable: 4505)	// functions of softrt.h that only JC2FX needs

static HnfxRenderer GRenderer;
static HnfxShaderCode GCode;
static volatile bool bCompiled = false;	// set last by the worker thread
static bool bStarted = false;
static bool bBroken = false;

HnfxWorld* HnfxNewWorld()
{
	HnfxWorld* World = new HnfxWorld;
	if (!hnfx_begin(World))
	{
		delete World;
		return nullptr;
	}
	return World;
}

bool HnfxAddMesh(HnfxWorld* World, TArray<float>& Corners)
{
	return hnfx_add(World, Corners.GetData(), Corners.Num() / 3) != 0;
}

void HnfxFinishWorld(HnfxWorld* World)
{
	hnfx_finish(World);
}

FString HnfxDescribe(const HnfxWorld* World)
{
	return FString::Printf(TEXT("%d pieces, %d triangles; %d pieces left out for lack of room or shape, %d broken triangles dropped"), World->added, World->w.ntri, World->refused, World->badTris);
}

void HnfxFreeWorld(HnfxWorld* World)
{
	if (World)
	{
		hnfx_end(World);
		delete World;
	}
}

bool HnfxCompileShaders(FString& Error)
{
	if (!bCompiled)
	{
		char Text[1024] = "";
		bCompiled = hnfx_compile(&GCode, Text, sizeof(Text));
		Error = ANSI_TO_TCHAR(Text);
	}
	return bCompiled;
}

static bool Start(void* Device)
{
	if (!bCompiled)
	{
		return false;		// not yet; nothing is wrong
	}
	if (!bStarted && !bBroken)
	{
		ID3D11Device* D3D = static_cast<ID3D11Device*>(Device);
		if (D3D && GRenderer.Init(D3D, &GCode))
		{
			bStarted = true;
		}
		else
		{
			bBroken = true;
		}
	}
	return bStarted;
}

bool HnfxSetWorld(void* D3D11Device, const HnfxWorld* World, FString& Error)
{
	const bool bOk = Start(D3D11Device) && GRenderer.SetWorld(World);
	if (!bOk)
	{
		Error = ANSI_TO_TCHAR(GRenderer.error);
	}
	return bOk;
}

void HnfxDropWorld()
{
	GRenderer.DropWorld();
}

FString HnfxDraw(void* D3D11Device, const FHnfxView& View)
{
	if (!bCompiled)
	{
		return FString(TEXT("the shaders are not ready yet"));
	}
	if (!Start(D3D11Device))
	{
		return FString(TEXT("could not start: ")) + ANSI_TO_TCHAR(GRenderer.error);
	}
	HnfxFrame Frame;
	FMemory::Memcpy(Frame.view, View.View, sizeof(Frame.view));
	FMemory::Memcpy(Frame.proj, View.Proj, sizeof(Frame.proj));
	Frame.depth = static_cast<ID3D11Texture2D*>(View.Depth);
	Frame.x = View.X;
	Frame.y = View.Y;
	Frame.w = View.W;
	Frame.h = View.H;
	Frame.mode = View.Mode;
	Frame.reach = 400.0f;
	Frame.divide = View.Divide;
	return GRenderer.Draw(Frame) ? FString() : FString(ANSI_TO_TCHAR(GRenderer.error));
}

float HnfxAgreement()
{
	return GRenderer.Agreement();
}

float HnfxGpuMs()
{
	return GRenderer.gpuMs;
}

void HnfxShutdown()
{
	if (bStarted)
	{
		GRenderer.Shutdown();
		bStarted = false;
	}
}
