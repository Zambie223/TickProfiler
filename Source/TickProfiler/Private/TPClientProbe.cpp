// Development probe for the client-side data planned for 0.2.0 (dev builds only, TICKPROFILER_DEV_COMMANDS=1).
//
// Answers, before anything is built on them, whether these sources are live in the Shipping client:
//  * the engine's own per-frame thread and GPU times (GGameThreadTime, GRenderThreadTime, GRHIThreadTime,
//    RHIGetGPUFrameCycles, GSwapBufferTime);
//  * timers on the frame stages outside the world tick: the game thread's wait for the render thread / GPU
//    (FFrameEndSync::Sync), Slate (FSlateApplication::Tick), viewport drawing (UGameEngine::RedrawViewports) and
//    blocking loads (FlushAsyncLoading);
//  * the shader pipeline counters, the engine's own PSO-hitch log lines (LogPSOHitching), and the GPU memory
//    budget (DXGI).
//
// TickProfiler.DevClientProbe [quit] waits for a game world, then runs fixed stages that change one load at a time
// (resolution scale, frame cap, a known game-thread cost, one stall) and logs one "[probe]" line per second.
// With "quit" the game exits after the last stage.

#include "CoreMinimal.h"

#if TICKPROFILER_DEV_COMMANDS

#include "Containers/Ticker.h"
#include "DynamicRHI.h"
#include "Engine/Engine.h"
#include "Engine/GameEngine.h"
#include "Engine/World.h"
#include "Framework/Application/SlateApplication.h"
#include "HAL/IConsoleManager.h"
#include "Misc/App.h"
#include "Misc/CoreMisc.h"
#include "Misc/CoreDelegates.h"
#include "Misc/OutputDevice.h"
#include "Misc/ScopeLock.h"
#include "Patching/NativeHookManager.h"
#include "PipelineStateCache.h"
#include "RenderingThread.h"
#include "RenderTimer.h"
#include "RHICommandList.h"
#include "RHIGlobals.h"
#include "Serialization/AsyncPackageLoader.h"
#include "ShaderPipelineCache.h"
#include "TPCollector.h"
#include "TPCore.h"
#include "UObject/UObjectGlobals.h"
#include <atomic>

#if PLATFORM_WINDOWS
#include "Windows/AllowWindowsPlatformTypes.h"
#include <dxgi1_4.h>
#include "Windows/HideWindowsPlatformTypes.h"
#endif

using namespace TickProfiler;

#define PROBE_LOG(Format, ...) UE_LOG(LogTickProfiler, Display, Format, ##__VA_ARGS__)

namespace
{
	// Hook timings: cycles and calls in the current frame (game thread only, so plain integers).
	struct FStageTimer
	{
		uint64 Cycles = 0;
		uint32 Calls = 0;
	};
	FStageTimer GSync, GSlate, GRedraw, GFlush;
	int32 GFlushDepth = 0; // FlushAsyncLoading(int32) may call the array overload: time the outermost call only

	struct FTimed
	{
		FStageTimer& Timer;
		uint64 Start;
		explicit FTimed(FStageTimer& InTimer) : Timer(InTimer), Start(FPlatformTime::Cycles64()) {}
		~FTimed()
		{
			Timer.Cycles += FPlatformTime::Cycles64() - Start;
			++Timer.Calls;
		}
	};

	double Ms64(const uint64 Cycles)
	{
		return FPlatformTime::ToMilliseconds64(Cycles);
	}

	/** Counts the engine's LogPSOHitching lines (written from any thread) and keeps the first few. */
	class FPsoLogTap final : public FOutputDevice
	{
	public:
		FPsoLogTap() : Category(TEXT("LogPSOHitching")) {}

		virtual void Serialize(const TCHAR* Text, ELogVerbosity::Type Verbosity, const FName& InCategory) override
		{
			if (InCategory != Category)
			{
				return;
			}
			Lines.fetch_add(1, std::memory_order_relaxed);
			FScopeLock Lock(&Section);
			if (Samples.Num() < 8)
			{
				Samples.Add(FString(Text).Left(300));
			}
		}
		virtual bool CanBeUsedOnAnyThread() const override { return true; }
		virtual bool CanBeUsedOnMultipleThreads() const override { return true; }

		TArray<FString> TakeSamples()
		{
			FScopeLock Lock(&Section);
			TArray<FString> Out = MoveTemp(Samples);
			Samples.Reset();
			return Out;
		}

		const FName Category;
		std::atomic<int32> Lines{0};
		FCriticalSection Section;
		TArray<FString> Samples;
	};

	struct FStage
	{
		const TCHAR* Name;
		double Seconds;
		const TCHAR* Commands; // ';'-separated, run when the stage starts
	};

	// Each stage changes one thing against "base". Expected effects are written down in the test plan.
	const FStage GStages[] = {
		{TEXT("settle"), 45.0, TEXT("")},
		{TEXT("base"), 20.0, TEXT("")},
		{TEXT("sp200"), 20.0, TEXT("r.ScreenPercentage 200")},
		{TEXT("sp50"), 20.0, TEXT("r.ScreenPercentage 50")},
		{TEXT("fps20"), 20.0, TEXT("r.ScreenPercentage 100;t.MaxFPS 20")},
		{TEXT("busy10"), 20.0, TEXT("t.MaxFPS 0;TickProfiler.DevBusy 10")},
		{TEXT("stall"), 6.0, TEXT("TickProfiler.DevBusy 0;TickProfiler.DevStall 500")},
	};
	constexpr int32 NumStages = UE_ARRAY_COUNT(GStages);

	class FClientProbe
	{
	public:
		static FClientProbe& Get()
		{
			static FClientProbe Probe;
			return Probe;
		}

		void Start(const bool bInQuit, FOutputDevice& Ar)
		{
			if (IsRunningDedicatedServer())
			{
				Ar.PROBE_LOG(TEXT("The client probe needs a rendering client."));
				return;
			}
			if (bRunning)
			{
				Ar.PROBE_LOG(TEXT("The client probe is already running."));
				return;
			}
			bQuit = bInQuit;
			bRunning = true;
			StartSeconds = FPlatformTime::Seconds();
			InstallHooks();
			if (!LogTap)
			{
				LogTap = new FPsoLogTap(); // never freed: GLog may write to it until exit
				GLog->AddOutputDevice(LogTap);
			}
			// LogPSOHitching is compiled in at All; per-hitch lines are Verbose.
			GEngine->Exec(nullptr, TEXT("log LogPSOHitching Verbose"));
			EndFrameHandle = FCoreDelegates::OnEndFrame.AddRaw(this, &FClientProbe::OnEndFrame);
			TickerHandle = FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateRaw(this, &FClientProbe::Tick), 0.0f);
			PROBE_LOG(TEXT("[probe] START quit=%d, waiting for a game world"), bQuit ? 1 : 0);
			LogOnce();
		}

	private:
		static void InstallHooks()
		{
			static bool bInstalled = false;
			if (bInstalled)
			{
				return;
			}
			bInstalled = true;
			SUBSCRIBE_METHOD_EXPLICIT(void(*)(FFrameEndSync::EFlushMode), FFrameEndSync::Sync, [](auto& Scope, FFrameEndSync::EFlushMode Mode)
			{
				if (!IsInGameThread())
				{
					return;
				}
				FTimed Timed(GSync);
				Scope(Mode);
			});
			SUBSCRIBE_METHOD_EXPLICIT(void(FSlateApplication::*)(ESlateTickType), FSlateApplication::Tick, [](auto& Scope, FSlateApplication* Self, ESlateTickType TickType)
			{
				FTimed Timed(GSlate);
				Scope(Self, TickType);
			});
			if (UGameEngine* GameEngine = Cast<UGameEngine>(GEngine))
			{
				SUBSCRIBE_METHOD_VIRTUAL(UGameEngine::RedrawViewports, GameEngine, [](auto& Scope, UGameEngine* Self, bool bShouldPresent)
				{
					FTimed Timed(GRedraw);
					Scope(Self, bShouldPresent);
				});
			}
			SUBSCRIBE_METHOD_EXPLICIT(void(*)(int32), FlushAsyncLoading, [](auto& Scope, int32 RequestId)
			{
				if (!IsInGameThread() || GFlushDepth > 0)
				{
					return;
				}
				++GFlushDepth;
				{
					FTimed Timed(GFlush);
					Scope(RequestId);
				}
				--GFlushDepth;
			});
			SUBSCRIBE_METHOD_EXPLICIT(void(*)(TConstArrayView<int32>), FlushAsyncLoading, [](auto& Scope, TConstArrayView<int32> RequestIds)
			{
				if (!IsInGameThread() || GFlushDepth > 0)
				{
					return;
				}
				++GFlushDepth;
				{
					FTimed Timed(GFlush);
					Scope(RequestIds);
				}
				--GFlushDepth;
			});
			PROBE_LOG(TEXT("[probe] hooks installed: FrameEndSync, SlateTick, RedrawViewports(%s), FlushAsyncLoading x2"),
				Cast<UGameEngine>(GEngine) ? TEXT("yes") : TEXT("no: GEngine is not a UGameEngine"));
		}

		void LogOnce()
		{
			PROBE_LOG(TEXT("[probe] RHI %s, adapter '%s', driver '%s' (internal %s), threaded rendering %d, RHI thread %d"),
				GDynamicRHI ? GDynamicRHI->GetName() : TEXT("none"), *GRHIAdapterName, *GRHIAdapterUserDriverVersion,
				*GRHIAdapterInternalDriverVersion, GIsThreadedRendering ? 1 : 0, IsRunningRHIInSeparateThread() ? 1 : 0);
			LogCvars(TEXT("start"));
#if PLATFORM_WINDOWS
			OpenAdapter();
#endif
		}

		static void LogCvars(const TCHAR* When)
		{
			static const TCHAR* Names[] = {
				TEXT("r.ScreenPercentage"), TEXT("t.MaxFPS"), TEXT("r.VSync"), TEXT("r.AntiAliasingMethod"),
				TEXT("r.DynamicGlobalIlluminationMethod"), TEXT("r.ReflectionMethod"), TEXT("r.Nanite"),
				TEXT("r.NGX.DLSS.Enable"), TEXT("r.Streamline.DLSSG.Enable"), TEXT("r.FidelityFX.FSR3.Enabled"),
				TEXT("r.FidelityFX.FSR.Enabled"), TEXT("r.XeSS.Enabled"), TEXT("r.PSOPrecaching"),
				TEXT("r.PSO.RuntimeCreationHitchThreshold"), TEXT("r.ShaderPipelineCache.Enabled"),
			};
			FString Text;
			for (const TCHAR* Name : Names)
			{
				if (IConsoleVariable* Var = IConsoleManager::Get().FindConsoleVariable(Name))
				{
					Text += FString::Printf(TEXT(" %s=%s"), Name, *Var->GetString());
				}
				else
				{
					Text += FString::Printf(TEXT(" %s=(none)"), Name);
				}
			}
			PROBE_LOG(TEXT("[probe] cvars at %s:%s"), When, *Text);
		}

#if PLATFORM_WINDOWS
		void OpenAdapter()
		{
			if (Adapter)
			{
				return;
			}
			IDXGIFactory1* Factory = nullptr;
			if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&Factory))) || !Factory)
			{
				PROBE_LOG(TEXT("[probe] DXGI factory not available"));
				return;
			}
			IDXGIAdapter1* Best = nullptr;
			SIZE_T BestMemory = 0;
			bool bNameMatch = false;
			IDXGIAdapter1* Candidate = nullptr;
			for (UINT Index = 0; Factory->EnumAdapters1(Index, &Candidate) != DXGI_ERROR_NOT_FOUND; ++Index)
			{
				DXGI_ADAPTER_DESC1 Desc;
				const bool bDesc = SUCCEEDED(Candidate->GetDesc1(&Desc));
				const bool bMatch = bDesc && GRHIAdapterName.Equals(Desc.Description, ESearchCase::IgnoreCase);
				if (bDesc && !(Desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) && ((bMatch && !bNameMatch) || (bMatch == bNameMatch && Desc.DedicatedVideoMemory > BestMemory)))
				{
					if (Best)
					{
						Best->Release();
					}
					Best = Candidate;
					BestMemory = Desc.DedicatedVideoMemory;
					bNameMatch = bMatch;
				}
				else
				{
					Candidate->Release();
				}
			}
			Factory->Release();
			if (Best)
			{
				if (FAILED(Best->QueryInterface(__uuidof(IDXGIAdapter3), reinterpret_cast<void**>(&Adapter))))
				{
					Adapter = nullptr;
				}
				Best->Release();
			}
			PROBE_LOG(TEXT("[probe] DXGI adapter for memory: %s (name match %d, dedicated %.0f MB)"),
				Adapter ? TEXT("found") : TEXT("not found"), bNameMatch ? 1 : 0, BestMemory / (1024.0 * 1024.0));
		}

		void QueryGpuMemory(double& OutUsedMb, double& OutBudgetMb) const
		{
			OutUsedMb = OutBudgetMb = -1.0;
			DXGI_QUERY_VIDEO_MEMORY_INFO Info;
			if (Adapter && SUCCEEDED(Adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &Info)))
			{
				OutUsedMb = Info.CurrentUsage / (1024.0 * 1024.0);
				OutBudgetMb = Info.Budget / (1024.0 * 1024.0);
			}
		}
		IDXGIAdapter3* Adapter = nullptr;
#else
		void QueryGpuMemory(double& OutUsedMb, double& OutBudgetMb) const
		{
			OutUsedMb = OutBudgetMb = -1.0;
		}
#endif

		static UWorld* FindGameWorld()
		{
			for (const FWorldContext& Context : GEngine->GetWorldContexts())
			{
				UWorld* World = Context.World();
				if (Context.WorldType == EWorldType::Game && World && World->HasBegunPlay() && World->GetMapName().Contains(TEXT("Persistent_Level")))
				{
					return World;
				}
			}
			return nullptr;
		}

		// Core ticker: runs inside the frame, so the stall stage lands in a timed frame.
		bool Tick(float)
		{
			if (!bRunning)
			{
				return false;
			}
			const double Now = FPlatformTime::Seconds();
			if (StageIndex < 0)
			{
				if (UWorld* World = FindGameWorld())
				{
					GameWorld = World;
					PROBE_LOG(TEXT("[probe] game world %s after %.1f s"), *World->GetMapName(), Now - StartSeconds);
					BeginStage(0, Now);
				}
				else if (Now - StartSeconds > 600.0)
				{
					PROBE_LOG(TEXT("[probe] FAIL: no game world within 600 s"));
					Finish();
				}
				return bRunning;
			}
			if (Now - StageStart >= GStages[StageIndex].Seconds)
			{
				if (StageIndex + 1 < NumStages)
				{
					BeginStage(StageIndex + 1, Now);
				}
				else
				{
					Finish();
				}
			}
			return bRunning;
		}

		void BeginStage(const int32 Index, const double Now)
		{
			StageIndex = Index;
			StageStart = Now;
			const FStage& Stage = GStages[Index];
			FCollector::Get().Mark(FString::Printf(TEXT("probe stage %s"), Stage.Name), TEXT("dev"));
			PROBE_LOG(TEXT("[probe] STAGE %s (%.0f s): %s"), Stage.Name, Stage.Seconds, *FString(Stage.Commands));
			TArray<FString> Commands;
			FString(Stage.Commands).ParseIntoArray(Commands, TEXT(";"));
			UWorld* World = GameWorld.Get();
			for (const FString& Command : Commands)
			{
				GEngine->Exec(World, *Command);
			}
			LogCvars(Stage.Name);
		}

		void Finish()
		{
			FCollector::Get().Mark(TEXT("probe done"), TEXT("dev"));
			PROBE_LOG(TEXT("[probe] DONE"));
			bRunning = false;
			FCoreDelegates::OnEndFrame.Remove(EndFrameHandle);
			GEngine->Exec(GameWorld.Get(), TEXT("TickProfiler.DevBusy 0"));
			if (bQuit)
			{
				FPlatformMisc::RequestExit(false, TEXT("TickProfiler client probe"));
			}
		}

		void OnEndFrame()
		{
			const uint64 SelfStart = FPlatformTime::Cycles64();
			const uint64 Now = SelfStart;
			if (LastEnd)
			{
				const double FrameMs = Ms64(Now - LastEnd);
				Second.Frames += 1;
				Second.FrameMs += FrameMs;
				Second.FrameMaxMs = FMath::Max(Second.FrameMaxMs, FrameMs);
				Second.IdleMs += FApp::GetIdleTime() * 1000.0;
				Second.GameMs += FPlatformTime::ToMilliseconds(GGameThreadTime);
				Second.RenderMs += FPlatformTime::ToMilliseconds(GRenderThreadTime);
				Second.RhiMs += FPlatformTime::ToMilliseconds(GRHIThreadTime);
				const double GpuMs = FPlatformTime::ToMilliseconds(RHIGetGPUFrameCycles(0));
				Second.GpuMs += GpuMs;
				Second.GpuMaxMs = FMath::Max(Second.GpuMaxMs, GpuMs);
				Second.SwapMs += FPlatformTime::ToMilliseconds(GSwapBufferTime);
				Second.SyncMs += Ms64(GSync.Cycles);
				Second.SlateMs += Ms64(GSlate.Cycles);
				Second.RedrawMs += Ms64(GRedraw.Cycles);
				Second.FlushMs += Ms64(GFlush.Cycles);
				Second.FlushMaxMs = FMath::Max(Second.FlushMaxMs, Ms64(GFlush.Cycles));
				Second.SyncCalls += GSync.Calls;
				Second.SlateCalls += GSlate.Calls;
				Second.RedrawCalls += GRedraw.Calls;
				Second.FlushCalls += GFlush.Calls;
			}
			LastEnd = Now;
			GSync = GSlate = GRedraw = GFlush = FStageTimer();

			if (!SecondStart)
			{
				SecondStart = Now;
			}
			else if (Ms64(Now - SecondStart) >= 1000.0 && Second.Frames > 0)
			{
				WriteSecond();
				Second = FSecond();
				SecondStart = Now;
			}
			SelfCycles += FPlatformTime::Cycles64() - SelfStart;
		}

		void WriteSecond()
		{
			const double N = Second.Frames;
			double VramUsed, VramBudget;
			QueryGpuMemory(VramUsed, VramBudget);
			const uint32 LegacyFlushCount = GFlushAsyncLoadingCount;
			const double LegacyFlushSec = GFlushAsyncLoadingTime;
			const int32 PsoLines = LogTap ? LogTap->Lines.load(std::memory_order_relaxed) : 0;
			const TCHAR* Stage = StageIndex >= 0 ? GStages[StageIndex].Name : TEXT("wait");
			PROBE_LOG(TEXT("[probe] S stage=%s frames=%.0f frame=%.2f max=%.1f idle=%.2f gt=%.2f rt=%.2f rhi=%.2f gpu=%.2f gpumax=%.1f swap=%.2f sync=%.2f slate=%.2f redraw=%.2f flush=%.2f flushmax=%.1f calls=%u/%u/%u/%u legacyflush=%u/%.3f async=%d precache=%u precompile=%d pcache=%u psolog=%d vram=%.0f/%.0f self=%.3f"),
				Stage, N, Second.FrameMs / N, Second.FrameMaxMs, Second.IdleMs / N, Second.GameMs / N, Second.RenderMs / N,
				Second.RhiMs / N, Second.GpuMs / N, Second.GpuMaxMs, Second.SwapMs / N, Second.SyncMs / N, Second.SlateMs / N,
				Second.RedrawMs / N, Second.FlushMs / N, Second.FlushMaxMs, Second.SyncCalls, Second.SlateCalls,
				Second.RedrawCalls, Second.FlushCalls, LegacyFlushCount, LegacyFlushSec, GetNumAsyncPackages(),
				PipelineStateCache::NumActivePrecacheRequests(), PipelineStateCache::GetNumActivePipelinePrecompileTasks(),
				FShaderPipelineCache::NumPrecompilesRemaining(), PsoLines, VramUsed, VramBudget, Ms64(SelfCycles) / N);
			SelfCycles = 0;
			if (LogTap)
			{
				for (const FString& Sample : LogTap->TakeSamples())
				{
					PROBE_LOG(TEXT("[probe] pso: %s"), *Sample);
				}
			}
		}

		struct FSecond
		{
			double Frames = 0, FrameMs = 0, FrameMaxMs = 0, IdleMs = 0, GameMs = 0, RenderMs = 0, RhiMs = 0, GpuMs = 0,
				GpuMaxMs = 0, SwapMs = 0, SyncMs = 0, SlateMs = 0, RedrawMs = 0, FlushMs = 0, FlushMaxMs = 0;
			uint32 SyncCalls = 0, SlateCalls = 0, RedrawCalls = 0, FlushCalls = 0;
		};

		bool bRunning = false;
		bool bQuit = false;
		double StartSeconds = 0.0;
		double StageStart = 0.0;
		int32 StageIndex = -1;
		TWeakObjectPtr<UWorld> GameWorld;
		FDelegateHandle EndFrameHandle;
		FTSTicker::FDelegateHandle TickerHandle;
		FPsoLogTap* LogTap = nullptr;
		uint64 LastEnd = 0;
		uint64 SecondStart = 0;
		uint64 SelfCycles = 0;
		FSecond Second;
	};

	FAutoConsoleCommandWithWorldArgsAndOutputDevice GDevClientProbeCommand(
		TEXT("TickProfiler.DevClientProbe"),
		TEXT("[dev] TickProfiler.DevClientProbe [quit] - waits for a game world, runs the client-data stages and logs one [probe] line per second; quit exits the game afterwards."),
		FConsoleCommandWithWorldArgsAndOutputDeviceDelegate::CreateLambda([](const TArray<FString>& Args, UWorld*, FOutputDevice& Ar)
		{
			const bool bQuit = Args.Num() >= 1 && Args[0].Equals(TEXT("quit"), ESearchCase::IgnoreCase);
			FClientProbe::Get().Start(bQuit, Ar);
		}));
}

#endif // TICKPROFILER_DEV_COMMANDS
