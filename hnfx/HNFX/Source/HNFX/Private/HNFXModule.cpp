// Collects the running level for the ray tracer and draws after Unreal's opaque pass, before tone mapping.
//
//   game thread: finds the meshes  ->  render thread: copies their buffers  ->  worker thread: builds the trees
//   ->  render thread: uploads them. Tick() moves from one step to the next, so nothing waits for anything.

#include "HNFX.h"
#include "RendererInterface.h"
#include "StaticMeshResources.h"
#include "Components/InstancedStaticMeshComponent.h"
#include "Containers/Ticker.h"

DEFINE_LOG_CATEGORY(LogHNFX);

static TAutoConsoleVariable<int32> CVarView(TEXT("hnfx.View"), 0,
	TEXT("0: off, 1: tint (does HNFX draw at the right moment?), 2: the traced world in grey, 3: traced world compared with the game's depth. F7 goes to the next."));
static TAutoConsoleVariable<int32> CVarDivide(TEXT("hnfx.Divide"), 2,
	TEXT("One ray every so many pixels in both directions. 2 = half resolution."));
static TAutoConsoleVariable<int32> CVarMovable(TEXT("hnfx.Movable"), 0,
	TEXT("1: also take things that can move, where they are now. Needs hnfx.Rebuild."));
static TAutoConsoleVariable<int32> CVarMaxTriangles(TEXT("hnfx.MaxMeshTriangles"), 30000,
	TEXT("Meshes with more triangles use a coarser level of detail or are left out. Needs hnfx.Rebuild."));

static bool GRebuild = false;
static void RequestRebuild()
{
	GRebuild = true;
}
static FAutoConsoleCommand GRebuildCommand(TEXT("hnfx.Rebuild"), TEXT("Collects the level again."), FConsoleCommandDelegate::CreateStatic(&RequestRebuild));

/** One mesh in one place. */
struct FHnfxPiece
{
	int32 Buffer;
	FMatrix ToWorld;
	float Size;
	TArray<FIntPoint> Ranges;	// first index, number of indices
};

/** The buffers of one level of detail, copied back from the graphics card: packaged games keep no other copy. */
struct FHnfxBuffer
{
	FVertexBufferRHIRef Vertices;
	FIndexBufferRHIRef Indices;
	uint32 Stride;
	bool b32Bit;
	TArray<uint8> VertexData;
	TArray<uint8> IndexData;
};

/** Everything on its way from the level to the graphics card. */
class FHnfxJob : public FRunnable
{
public:
	TArray<FHnfxBuffer> Buffers;
	TArray<FHnfxPiece> Pieces;
	TArray<float> Ground;		// finished triangles, metres
	HnfxWorld* World;
	FString Error;
	FThreadSafeCounter Copied, Built, Uploaded;
	bool bUploadOk;
	FRunnableThread* Thread;

	FHnfxJob() : World(nullptr), bUploadOk(false), Thread(nullptr) {}
	virtual ~FHnfxJob()
	{
		if (Thread)
		{
			Thread->WaitForCompletion();
			delete Thread;
		}
		HnfxFreeWorld(World);
	}

	void Copy_RenderThread()
	{
		for (int32 i = 0; i < Buffers.Num(); i++)
		{
			FHnfxBuffer& B = Buffers[i];
			const uint32 VertexBytes = B.Vertices->GetSize();
			const uint32 IndexBytes = B.Indices->GetSize();
			if (VertexBytes > 0 && IndexBytes > 0)
			{
				if (const void* Data = RHILockVertexBuffer(B.Vertices, 0, VertexBytes, RLM_ReadOnly))
				{
					B.VertexData.Append(static_cast<const uint8*>(Data), VertexBytes);
				}
				RHIUnlockVertexBuffer(B.Vertices);
				if (const void* Data = RHILockIndexBuffer(B.Indices, 0, IndexBytes, RLM_ReadOnly))
				{
					B.IndexData.Append(static_cast<const uint8*>(Data), IndexBytes);
				}
				RHIUnlockIndexBuffer(B.Indices);
			}
			B.Vertices.SafeRelease();
			B.Indices.SafeRelease();
		}
		Copied.Increment();
	}

	virtual uint32 Run() override
	{
		if (HnfxCompileShaders(Error))
		{
			World = HnfxNewWorld();
			if (!World)
			{
				Error = TEXT("not enough memory");
			}
		}
		if (World)
		{
			if (Ground.Num() > 0)
			{
				HnfxAddMesh(World, Ground);
			}
			TArray<float> Corners;
			for (int32 i = 0; i < Pieces.Num(); i++)
			{
				const FHnfxPiece& Piece = Pieces[i];
				const FHnfxBuffer& B = Buffers[Piece.Buffer];
				const int32 NumIndices = B.IndexData.Num() / (B.b32Bit ? 4 : 2);
				Corners.Reset();
				for (int32 r = 0; r < Piece.Ranges.Num(); r++)
				{
					const int32 End = FMath::Min(Piece.Ranges[r].X + Piece.Ranges[r].Y, NumIndices);
					for (int32 k = Piece.Ranges[r].X; k < End; k++)
					{
						const uint32 V = B.b32Bit ? reinterpret_cast<const uint32*>(B.IndexData.GetData())[k] : reinterpret_cast<const uint16*>(B.IndexData.GetData())[k];
						FVector Local(0.0f, 0.0f, 0.0f);
						if ((uint64(V) * B.Stride + 12) <= uint64(B.VertexData.Num()))
						{
							FMemory::Memcpy(&Local, B.VertexData.GetData() + V * B.Stride, 12);
						}
						FVector P(Piece.ToWorld.TransformPosition(Local));
						P *= 0.01f;
						Corners.Add(P.X);
						Corners.Add(P.Y);
						Corners.Add(P.Z);
					}
				}
				if (Corners.Num() >= 9)
				{
					HnfxAddMesh(World, Corners);
				}
			}
			HnfxFinishWorld(World);
		}
		Built.Increment();
		return 0;
	}

	void Upload_RenderThread(void* Device)
	{
		bUploadOk = HnfxSetWorld(Device, World, Error);
		Uploaded.Increment();
	}
};

/** Shared with the render thread. */
static volatile int32 GView = 0;
static volatile int32 GDivide = 2;
static void* GDevice = nullptr;

class FHNFXModule : public IModuleInterface
{
public:
	virtual void StartupModule() override
	{
		Job = nullptr;
		bRunning = false;
		if (IsRunningCommandlet() || IsRunningDedicatedServer() || !GDynamicRHI)
		{
			return;
		}
		if (!FModuleManager::Get().IsModuleLoaded(TEXT("D3D11RHI")))
		{
			UE_LOG(LogHNFX, Warning, TEXT("HNFX needs DirectX 11 and stays off"));
			return;
		}
		GDevice = GDynamicRHI->RHIGetNativeDevice();
		if (!GDevice)
		{
			UE_LOG(LogHNFX, Warning, TEXT("Unreal gave no DirectX 11 device, HNFX stays off"));
			return;
		}
		FModuleManager::LoadModuleChecked<IRendererModule>(TEXT("Renderer")).RegisterPostOpaqueRenderDelegate(FPostOpaqueRenderDelegate::CreateStatic(&FHNFXModule::Draw_RenderThread));
		TickHandle = FTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateRaw(this, &FHNFXModule::Tick), 0.0f);
		bRunning = true;
		UE_LOG(LogHNFX, Log, TEXT("HNFX 0.1 started. F7 or hnfx.View changes the view"));
	}

	virtual void ShutdownModule() override
	{
		if (!bRunning)
		{
			return;
		}
		bRunning = false;
		GView = 0;
		FTicker::GetCoreTicker().RemoveTicker(TickHandle);
		if (FModuleManager::Get().IsModuleLoaded(TEXT("Renderer")))
		{
			FModuleManager::LoadModuleChecked<IRendererModule>(TEXT("Renderer")).RegisterPostOpaqueRenderDelegate(FPostOpaqueRenderDelegate());
		}
		FlushRenderingCommands();
		delete Job;
		Job = nullptr;
		HnfxShutdown();		// the render thread has nothing left to do for us
	}

private:
	FHnfxJob* Job;
	int32 Step;
	bool bRunning;
	TWeakObjectPtr<UWorld> Level;
	FDelegateHandle TickHandle;

	static UWorld* FindLevel()
	{
		const TIndirectArray<FWorldContext>& Contexts = GEngine->GetWorldContexts();
		for (int32 i = 0; i < Contexts.Num(); i++)
		{
			UWorld* World = Contexts[i].World();
			if (World && (Contexts[i].WorldType == EWorldType::Game || Contexts[i].WorldType == EWorldType::PIE) && World->HasBegunPlay())
			{
				return World;
			}
		}
		return nullptr;
	}

	bool Tick(float DeltaTime)
	{
		if (!GEngine)
		{
			return true;
		}
		UWorld* World = FindLevel();
		if (World)
		{
			APlayerController* Player = World->GetFirstPlayerController();
			if (Player && Player->WasInputKeyJustPressed(EKeys::F7))
			{
				static const TCHAR* Names[] = { TEXT("off"), TEXT("tint"), TEXT("traced world"), TEXT("comparison: green agrees, red only in the traced world, blue only in the game") };
				const int32 Next = (FMath::Clamp(CVarView.GetValueOnGameThread(), 0, 3) + 1) % 4;
				CVarView.AsVariable()->Set(Next, ECVF_SetByConsole);	// or a value typed into the console would win
				GEngine->AddOnScreenDebugMessage(int32(0x484E4658), 4.0f, FColor::Yellow, FString(TEXT("HNFX: ")) + Names[Next]);
			}
		}
		GView = World ? CVarView.GetValueOnGameThread() : 0;
		GDivide = FMath::Clamp(CVarDivide.GetValueOnGameThread(), 1, 8);

		if (Job)
		{
			Advance();
		}
		else if (World != Level.Get() || (World && GRebuild))
		{
			if (!World)
			{
				Level = nullptr;
				DropWorld();
			}
			else if (World->GetTimeSeconds() > 1.0f)		// the level has put everything in its place
			{
				Level = World;
				GRebuild = false;
				DropWorld();
				Collect(World);
			}
		}
		return true;
	}

	static void DropWorld()
	{
		ENQUEUE_UNIQUE_RENDER_COMMAND(HnfxDropWorldCommand,
		{
			HnfxDropWorld();
		});
	}

	void Advance()
	{
		if (Step == 0 && Job->Copied.GetValue())
		{
			Step = 1;
			Job->Thread = FRunnableThread::Create(Job, TEXT("HNFX"), 0, TPri_BelowNormal);
			if (!Job->Thread)
			{
				Job->Run();
			}
		}
		else if (Step == 1 && Job->Built.GetValue())
		{
			if (!Job->World)
			{
				UE_LOG(LogHNFX, Error, TEXT("No traced world: %s"), *Job->Error);
				delete Job;
				Job = nullptr;
				return;
			}
			Step = 2;
			UE_LOG(LogHNFX, Log, TEXT("World built: %s"), *HnfxDescribe(Job->World));
			ENQUEUE_UNIQUE_RENDER_COMMAND_ONEPARAMETER(HnfxUploadCommand, FHnfxJob*, Current, Job,
			{
				Current->Upload_RenderThread(GDevice);
			});
		}
		else if (Step == 2 && Job->Uploaded.GetValue())
		{
			if (Job->bUploadOk)
			{
				UE_LOG(LogHNFX, Log, TEXT("World is on the graphics card"));
			}
			else
			{
				UE_LOG(LogHNFX, Error, TEXT("Upload failed: %s"), *Job->Error);
			}
			delete Job;
			Job = nullptr;
		}
	}

	/** Landscapes are not meshes: their collision is felt out with vertical lines, 16 cells per component and direction. */
	static bool AddGround(UPrimitiveComponent* Component, TArray<float>& Out)
	{
		enum { Cells = 16 };
		const FBoxSphereBounds Bounds = Component->Bounds;
		const FVector Low = Bounds.Origin - Bounds.BoxExtent;
		const FVector High = Bounds.Origin + Bounds.BoxExtent;
		const FCollisionQueryParams Params(FName(TEXT("HNFX")), true, nullptr);
		TArray<FVector> Points;
		TArray<bool> Found;
		for (int32 y = 0; y <= Cells; y++)
		{
			for (int32 x = 0; x <= Cells; x++)
			{
				// a hair inside, or the lines at the border miss
				const float U = FMath::Clamp(float(x) / Cells, 0.0005f, 0.9995f);
				const float V = FMath::Clamp(float(y) / Cells, 0.0005f, 0.9995f);
				const FVector At(Low.X + (High.X - Low.X) * U, Low.Y + (High.Y - Low.Y) * V, 0.0f);
				FHitResult Hit;
				const bool bHit = Component->LineTraceComponent(Hit, FVector(At.X, At.Y, High.Z + 100.0f), FVector(At.X, At.Y, Low.Z - 100.0f), Params);
				Points.Add(bHit ? Hit.ImpactPoint * 0.01f : FVector(0.0f, 0.0f, 0.0f));
				Found.Add(bHit);
			}
		}
		bool bAny = false;
		for (int32 y = 0; y < Cells; y++)
		{
			for (int32 x = 0; x < Cells; x++)
			{
				const int32 A = y * (Cells + 1) + x;
				const int32 Quad[6] = { A, A + 1, A + Cells + 1, A + 1, A + Cells + 2, A + Cells + 1 };
				if (Found[Quad[0]] && Found[Quad[1]] && Found[Quad[2]] && Found[Quad[4]])
				{
					for (int32 k = 0; k < 6; k++)
					{
						Out.Add(Points[Quad[k]].X);
						Out.Add(Points[Quad[k]].Y);
						Out.Add(Points[Quad[k]].Z);
					}
					bAny = true;
				}
			}
		}
		return bAny;
	}

	void Collect(UWorld* World)
	{
		Job = new FHnfxJob;
		Step = 0;
		const bool bMovable = CVarMovable.GetValueOnGameThread() != 0;
		const uint32 MaxTriangles = uint32(FMath::Max(CVarMaxTriangles.GetValueOnGameThread(), 100));
		int32 NumHidden = 0, NumMovable = 0, NumClear = 0, NumHeavy = 0, NumHuge = 0, NumGround = 0;
		TMap<const void*, int32> Known;

		for (TObjectIterator<UPrimitiveComponent> It; It; ++It)
		{
			if (It->GetWorld() == World && It->IsRegistered() && !It->IsPendingKill() && It->GetClass()->GetName() == TEXT("LandscapeHeightfieldCollisionComponent"))
			{
				NumGround += AddGround(*It, Job->Ground) ? 1 : 0;
			}
		}

		for (TObjectIterator<UStaticMeshComponent> It; It; ++It)
		{
			UStaticMeshComponent* Component = *It;
			if (Component->GetWorld() != World || !Component->IsRegistered() || Component->IsPendingKill() || !Component->StaticMesh || !Component->StaticMesh->RenderData)
			{
				continue;
			}
			const AActor* Owner = Component->GetOwner();
			if (!Component->IsVisible() || Component->bHiddenInGame || (Owner && Owner->bHidden))
			{
				NumHidden++;
				continue;
			}
			if (Component->Mobility == EComponentMobility::Movable && !bMovable)
			{
				NumMovable++;
				continue;
			}
			if (Component->Bounds.SphereRadius > 100000.0f)		// the sky
			{
				NumHuge++;
				continue;
			}

			// the finest level of detail that is not too heavy
			const TIndirectArray<FStaticMeshLODResources>& Lods = Component->StaticMesh->RenderData->LODResources;
			int32 Lod = 0;
			uint32 Triangles = 0;
			for (; Lod < Lods.Num(); Lod++)
			{
				Triangles = 0;
				for (int32 s = 0; s < Lods[Lod].Sections.Num(); s++)
				{
					Triangles += Lods[Lod].Sections[s].NumTriangles;
				}
				if (Triangles <= MaxTriangles)
				{
					break;
				}
			}
			if (Lod >= Lods.Num())
			{
				NumHeavy++;
				UE_LOG(LogHNFX, Log, TEXT("Left out, %u triangles: %s"), Triangles, *Component->StaticMesh->GetName());
				continue;
			}
			const FStaticMeshLODResources& Mesh = Lods[Lod];
			FRHIVertexBuffer* Vertices = Mesh.PositionVertexBuffer.VertexBufferRHI;
			FRHIIndexBuffer* Indices = Mesh.IndexBuffer.IndexBufferRHI;
			if (!Vertices || !Indices)
			{
				continue;
			}

			FHnfxPiece Piece;
			for (int32 s = 0; s < Mesh.Sections.Num(); s++)
			{
				const FStaticMeshSection& Section = Mesh.Sections[s];
				UMaterialInterface* Material = Component->GetMaterial(Section.MaterialIndex);
				if (!Material || Material->GetBlendMode(true) == BLEND_Opaque)
				{
					Piece.Ranges.Add(FIntPoint(int32(Section.FirstIndex), int32(Section.NumTriangles * 3)));
				}
			}
			if (Piece.Ranges.Num() == 0)
			{
				NumClear++;
				continue;
			}

			const int32* Before = Known.Find(Vertices);
			if (Before)
			{
				Piece.Buffer = *Before;
			}
			else
			{
				Piece.Buffer = Job->Buffers.AddDefaulted();
				FHnfxBuffer& B = Job->Buffers[Piece.Buffer];
				B.Vertices = Vertices;
				B.Indices = Indices;
				B.Stride = Mesh.PositionVertexBuffer.GetStride();
				B.b32Bit = Mesh.IndexBuffer.Is32Bit();
				Known.Add(Vertices, Piece.Buffer);
			}

			const FMatrix ToWorld = Component->ComponentToWorld.ToMatrixWithScale();
			Piece.Size = Component->Bounds.SphereRadius;
			if (const UInstancedStaticMeshComponent* Many = Cast<UInstancedStaticMeshComponent>(Component))
			{
				Piece.Size = Component->StaticMesh->GetBounds().SphereRadius;
				for (int32 i = 0; i < Many->PerInstanceSMData.Num(); i++)
				{
					Piece.ToWorld = Many->PerInstanceSMData[i].Transform * ToWorld;
					Job->Pieces.Add(Piece);
				}
			}
			else
			{
				Piece.ToWorld = ToWorld;
				Job->Pieces.Add(Piece);
			}
		}

		// big things first, in case there is not room for all
		Job->Pieces.Sort([](const FHnfxPiece& A, const FHnfxPiece& B) { return A.Size > B.Size; });

		UE_LOG(LogHNFX, Log, TEXT("%s: %d pieces of %d meshes, %d landscape parts. Left out: %d movable, %d hidden, %d see-through, %d too heavy, %d sky"),
			*World->GetMapName(), Job->Pieces.Num(), Job->Buffers.Num(), NumGround, NumMovable, NumHidden, NumClear, NumHeavy, NumHuge);

		ENQUEUE_UNIQUE_RENDER_COMMAND_ONEPARAMETER(HnfxCopyCommand, FHnfxJob*, Current, Job,
		{
			Current->Copy_RenderThread();
		});
	}

	static void Draw_RenderThread(FPostOpaqueRenderParameters& Parameters)
	{
		const int32 Mode = GView;
		if (Mode < 1 || Mode > 3 || Parameters.ViewportRect.Width() < 320)		// small: thumbnails
		{
			return;
		}
		// what Unreal has recorded so far has to reach DirectX before we draw
		FRHICommandListExecutor::GetImmediateCommandList().ImmediateFlush(EImmediateFlushType::FlushRHIThread);

		FHnfxView View;
		FMemory::Memcpy(View.View, &Parameters.ViewMatrix.M[0][0], sizeof(View.View));
		FMemory::Memcpy(View.Proj, &Parameters.ProjMatrix.M[0][0], sizeof(View.Proj));
		View.View[12] *= 0.01f;		// centimetres to metres
		View.View[13] *= 0.01f;
		View.View[14] *= 0.01f;
		View.Proj[14] *= 0.01f;
		View.Depth = Parameters.DepthTexture ? Parameters.DepthTexture->GetNativeResource() : nullptr;
		View.X = Parameters.ViewportRect.Min.X;
		View.Y = Parameters.ViewportRect.Min.Y;
		View.W = Parameters.ViewportRect.Width();
		View.H = Parameters.ViewportRect.Height();
		View.Mode = Mode;
		View.Divide = GDivide;
		const FString Problem = HnfxDraw(GDevice, View);

		static FString LastProblem;
		if (Problem != LastProblem)
		{
			LastProblem = Problem;
			if (Problem.Len() > 0)
			{
				UE_LOG(LogHNFX, Warning, TEXT("Not drawn: %s"), *Problem);
			}
			else
			{
				UE_LOG(LogHNFX, Log, TEXT("Drawing"));
			}
		}
		static double LastReport = 0.0;
		const double Now = FPlatformTime::Seconds();
		if (Problem.Len() == 0 && Now - LastReport > 5.0)
		{
			LastReport = Now;
			UE_LOG(LogHNFX, Log, TEXT("View %d, %dx%d, one ray every %d pixels: %.2f ms on the graphics card"), Mode, View.W, View.H, View.Divide, HnfxGpuMs());
			if (Mode == 3)
			{
				UE_LOG(LogHNFX, Log, TEXT("The traced world agrees with the game on %.1f %% of the picture"), HnfxAgreement() * 100.0f);
			}
		}
	}
};

IMPLEMENT_MODULE(FHNFXModule, HNFX)
