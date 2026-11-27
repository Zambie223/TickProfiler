#include "TPClient.h"

#include "DynamicRHI.h"
#include "Dom/JsonObject.h"
#include "Engine/Engine.h"
#include "Engine/World.h"
#include "FGChatManager.h"
#include "FGPlayerController.h"
#include "GameFramework/GameStateBase.h"
#include "HAL/IConsoleManager.h"
#include "Misc/App.h"
#include "Misc/OutputDevice.h"
#include "RenderTimer.h"
#include "RHICommandList.h"
#include "RHIGlobals.h"
#include "RenderingThread.h"
#include "TPCollector.h"
#include "TPCore.h"
#include "UnrealEngine.h"
#include <atomic>

#if PLATFORM_WINDOWS
#include "Windows/AllowWindowsPlatformTypes.h"
#include <dxgi1_4.h>
#include "Windows/HideWindowsPlatformTypes.h"
#endif

namespace TickProfiler::Client
{
	namespace
	{
		/**
		 * Counts the engine's LogPSOHitching lines. They are written from whichever thread created the pipeline state
		 * (render, RHI or a worker), so only atomics here. Text: "Runtime graphics PSO creation hitch (465.73 msec) for
		 * <name> (precache status: Missed)"; the name is empty in the Shipping game.
		 */
		class FShaderHitchTap final : public FOutputDevice
		{
		public:
			virtual void Serialize(const TCHAR* Text, ELogVerbosity::Type Verbosity, const FName& InCategory) override
			{
				if (!bEnabled.load(std::memory_order_relaxed) || InCategory != Category)
				{
					return;
				}
				// The summary line logged every 50 hitches has no "hitch (" part and is not counted.
				const TCHAR* Open = Text ? FCString::Strstr(Text, TEXT("hitch (")) : nullptr;
				if (!Open)
				{
					return;
				}
				Count.fetch_add(1, std::memory_order_relaxed);
				const uint32 Micros = static_cast<uint32>(FMath::Clamp(FCString::Atod(Open + 7) * 1000.0, 0.0, 4.0e9));
				uint32 Seen = MaxMicros.load(std::memory_order_relaxed);
				while (Micros > Seen && !MaxMicros.compare_exchange_weak(Seen, Micros, std::memory_order_relaxed))
				{
				}
			}
			virtual bool CanBeUsedOnAnyThread() const override { return true; }
			virtual bool CanBeUsedOnMultipleThreads() const override { return true; }

			const FName Category{TEXT("LogPSOHitching")};
			std::atomic<bool> bEnabled{false};
			std::atomic<uint32> Count{0};
			std::atomic<uint32> MaxMicros{0};
		};

		FShaderHitchTap* GTap = nullptr; // never freed: GLog may write to it until the process ends
		bool GShaderLogOn = false;

		/** Cvars that change frame cost or the frame cap. Missing ones (an upscaler plugin that is not loaded) are skipped. */
		const TCHAR* const GRenderCvarNames[] = {
			TEXT("r.ScreenPercentage"), TEXT("t.MaxFPS"), TEXT("r.VSync"), TEXT("r.AntiAliasingMethod"),
			TEXT("r.NGX.DLSS.Enable"), TEXT("r.Streamline.DLSSG.Enable"), TEXT("r.FidelityFX.FSR.Enabled"),
			TEXT("r.XeSS.Enabled"), TEXT("r.Nanite"), TEXT("r.DynamicGlobalIlluminationMethod"),
			TEXT("r.ReflectionMethod"), TEXT("r.PSOPrecaching"),
		};
		constexpr int32 NumRenderCvars = UE_ARRAY_COUNT(GRenderCvarNames);
		IConsoleVariable* GRenderCvars[NumRenderCvars] = {};
		bool GRenderCvarsFound = false;
		FString GLastRenderValues[NumRenderCvars + 1]; // + resolution / window mode
		bool GHaveRenderValues = false;

		void FindRenderCvars()
		{
			if (GRenderCvarsFound)
			{
				return;
			}
			GRenderCvarsFound = true;
			for (int32 Index = 0; Index < NumRenderCvars; ++Index)
			{
				GRenderCvars[Index] = IConsoleManager::Get().FindConsoleVariable(GRenderCvarNames[Index]);
			}
		}

		FString DescribeResolution()
		{
			const TCHAR* Mode = TEXT("?");
			switch (GSystemResolution.WindowMode)
			{
			case EWindowMode::Fullscreen: Mode = TEXT("fullscreen"); break;
			case EWindowMode::WindowedFullscreen: Mode = TEXT("borderless"); break;
			case EWindowMode::Windowed: Mode = TEXT("windowed"); break;
			default: break;
			}
			return FString::Printf(TEXT("%ux%u %s"), GSystemResolution.ResX, GSystemResolution.ResY, Mode);
		}

#if PLATFORM_WINDOWS
		// DXGI is loaded at run time instead of linked, so the dedicated server binaries never import dxgi.dll.
		std::atomic<IDXGIAdapter3*> GAdapter{nullptr};

		void OpenAdapter()
		{
			if (GAdapter.load())
			{
				return;
			}
			void* Dll = FPlatformProcess::GetDllHandle(TEXT("dxgi.dll"));
			using FCreateFactory1 = HRESULT(WINAPI*)(REFIID, void**);
			const FCreateFactory1 Create = Dll ? reinterpret_cast<FCreateFactory1>(FPlatformProcess::GetDllExport(Dll, TEXT("CreateDXGIFactory1"))) : nullptr;
			IDXGIFactory1* Factory = nullptr;
			if (!Create || FAILED(Create(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&Factory))) || !Factory)
			{
				UE_LOG(LogTickProfiler, Display, TEXT("GPU memory: DXGI is not available"));
				return;
			}
			// The adapter the game renders on: matched by name, else the one with the most dedicated memory.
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
			IDXGIAdapter3* Adapter = nullptr;
			if (Best)
			{
				if (FAILED(Best->QueryInterface(__uuidof(IDXGIAdapter3), reinterpret_cast<void**>(&Adapter))))
				{
					Adapter = nullptr;
				}
				Best->Release();
			}
			GAdapter.store(Adapter); // kept until the process ends
			UE_LOG(LogTickProfiler, Display, TEXT("GPU memory: %s (adapter %s, %.0f MB dedicated)"), Adapter ? TEXT("reading the DXGI budget") : TEXT("not available"),
				bNameMatch ? TEXT("matched by name") : TEXT("with the most memory"), BestMemory / (1024.0 * 1024.0));
		}
#endif

		void PostLocal(const TWeakObjectPtr<AFGPlayerController>& Controller, const TArray<FString>& Lines)
		{
			AFGPlayerController* Player = Controller.Get();
			UWorld* World = Player ? Player->GetWorld() : nullptr;
			AFGChatManager* Chat = World ? AFGChatManager::Get(World) : nullptr;
			if (!Chat)
			{
				for (const FString& Line : Lines)
				{
					UE_LOG(LogTickProfiler, Display, TEXT("/perf client: %s"), *Line);
				}
				return;
			}
			const AGameStateBase* GameState = World->GetGameState();
			for (const FString& Line : Lines)
			{
				FChatMessageStruct Message;
				Message.MessageText = FText::FromString(Line);
				Message.MessageType = EFGChatMessageType::CMT_CustomMessage;
				Message.ServerTimeStamp = GameState ? static_cast<float>(GameState->GetServerWorldTimeSeconds()) : 0.0f;
				Message.MessageSenderColor = FLinearColor(0.3f, 0.8f, 1.0f);
				Message.MessageSender = FText::FromString(TEXT("Tick Profiler (this PC)"));
				Chat->AddChatMessageToReceived(Message);
			}
		}

		/**
		 * "/perf client <sub>" typed on this machine. SML still forwards every "/" line to the server and cannot be
		 * stopped from doing so; the server's /perf ignores "client" (TPChatCommand.cpp).
		 */
		void HandleLocalChat(const TWeakObjectPtr<AFGPlayerController>& Controller, const FString& Message)
		{
			TArray<FString> Words;
			Message.TrimStartAndEnd().ParseIntoArrayWS(Words);
			if (Words.Num() < 2 || !(Words[0].Equals(TEXT("/perf"), ESearchCase::IgnoreCase) || Words[0].Equals(TEXT("/tickprofiler"), ESearchCase::IgnoreCase))
				|| !Words[1].Equals(TEXT("client"), ESearchCase::IgnoreCase))
			{
				return;
			}
			FCollector& Collector = FCollector::Get();
			const FString Sub = Words.Num() > 2 ? Words[2].ToLower() : TEXT("summary");
			const int32 Number = Words.Num() > 3 && Words[3].IsNumeric() ? FCString::Atoi(*Words[3]) : -1;
			TArray<FString> Lines;
			if (Sub == TEXT("mark"))
			{
				Words.RemoveAt(0, 3);
				const FString Text = FString::Join(Words, TEXT(" "));
				Collector.Mark(Text.IsEmpty() ? TEXT("(mark)") : Text, TEXT("chat on this PC"));
				Lines.Add(TEXT("Marked in this PC's capture."));
			}
			else if (Sub == TEXT("summary"))
			{
				Collector.DescribeSummary(Lines, Number > 0 ? Number : 5);
			}
			else if (Sub == TEXT("hitches"))
			{
				Collector.DescribeHitches(Lines, Number > 0 ? Number : 3);
			}
			else if (Sub == TEXT("status"))
			{
				Collector.DescribeStatus(Lines);
			}
			else
			{
				Lines.Add(TEXT("/perf client [summary [N] | hitches [N] | status | mark <text>] - this PC's own capture"));
			}
			PostLocal(Controller, Lines);
		}
	}

	bool IsActive()
	{
		return !IsRunningDedicatedServer() && FApp::CanEverRender();
	}

	void Startup()
	{
		if (!IsActive())
		{
			return;
		}
		AFGPlayerController::PlayerControllerBegunPlay.AddLambda([](AFGPlayerController* Controller)
		{
			if (!Controller || !Controller->IsLocalController())
			{
				return;
			}
			const TWeakObjectPtr<AFGPlayerController> Weak(Controller);
			Controller->ChatMessageEntered.AddLambda([Weak](const FString& Message, bool&)
			{
				HandleLocalChat(Weak, Message);
			});
		});
	}

	void OnSessionStart(const bool bShaderHitchLog)
	{
		if (!IsActive())
		{
			return;
		}
#if PLATFORM_WINDOWS
		OpenAdapter();
#endif
		FindRenderCvars();
		SetShaderHitchLog(bShaderHitchLog);
	}

	void SetShaderHitchLog(const bool bEnabled)
	{
		if (!IsActive() || !GEngine || bEnabled == GShaderLogOn)
		{
			return;
		}
		if (!GTap)
		{
			GTap = new FShaderHitchTap();
			GLog->AddOutputDevice(GTap);
		}
		GShaderLogOn = bEnabled;
		GTap->bEnabled.store(bEnabled, std::memory_order_relaxed);
		// LogPSOHitching is defined at Log verbosity; the per-hitch lines are Verbose.
		GEngine->Exec(nullptr, bEnabled ? TEXT("log LogPSOHitching Verbose") : TEXT("log LogPSOHitching Log"), *GLog);
	}

	FFrameTimes ReadFrameTimes()
	{
		FFrameTimes Times;
		if (!IsActive())
		{
			return Times;
		}
		Times.GameMs = FPlatformTime::ToMilliseconds(GGameThreadTime);
		Times.RenderMs = FPlatformTime::ToMilliseconds(GRenderThreadTime);
		Times.RhiMs = FPlatformTime::ToMilliseconds(GRHIThreadTime);
		Times.GpuMs = FPlatformTime::ToMilliseconds(RHIGetGPUFrameCycles(0));
		return Times;
	}

	void DrainShaderHitches(uint32& OutCount, double& OutMaxMs)
	{
		OutCount = 0;
		OutMaxMs = 0.0;
		if (GTap)
		{
			OutCount = GTap->Count.exchange(0, std::memory_order_relaxed);
			OutMaxMs = GTap->MaxMicros.exchange(0, std::memory_order_relaxed) / 1000.0;
		}
	}

	void QueryGpuMemory(double& OutUsedMb, double& OutBudgetMb)
	{
		OutUsedMb = OutBudgetMb = -1.0;
#if PLATFORM_WINDOWS
		DXGI_QUERY_VIDEO_MEMORY_INFO Info;
		IDXGIAdapter3* Adapter = GAdapter.load();
		if (Adapter && SUCCEEDED(Adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &Info)))
		{
			OutUsedMb = Info.CurrentUsage / (1024.0 * 1024.0);
			OutBudgetMb = Info.Budget / (1024.0 * 1024.0);
		}
#endif
	}

	void DescribeRender(FJsonObject& Out)
	{
		if (!IsActive())
		{
			return;
		}
		FindRenderCvars();
		Out.SetStringField(TEXT("rhi"), GDynamicRHI ? GDynamicRHI->GetName() : TEXT("none"));
		Out.SetStringField(TEXT("adapter"), GRHIAdapterName);
		Out.SetStringField(TEXT("driver"), GRHIAdapterUserDriverVersion);
		Out.SetBoolField(TEXT("threaded_rendering"), GIsThreadedRendering);
		Out.SetBoolField(TEXT("rhi_thread"), IsRunningRHIInSeparateThread());
		Out.SetStringField(TEXT("resolution"), DescribeResolution());
		for (int32 Index = 0; Index < NumRenderCvars; ++Index)
		{
			if (GRenderCvars[Index])
			{
				Out.SetStringField(GRenderCvarNames[Index], GRenderCvars[Index]->GetString());
			}
		}
	}

	FString CheckRenderSettings()
	{
		if (!IsActive())
		{
			return FString();
		}
		FindRenderCvars();
		FString Changes;
		for (int32 Index = 0; Index <= NumRenderCvars; ++Index)
		{
			FString Value;
			const TCHAR* Name = TEXT("resolution");
			if (Index < NumRenderCvars)
			{
				if (!GRenderCvars[Index])
				{
					continue;
				}
				Value = GRenderCvars[Index]->GetString();
				Name = GRenderCvarNames[Index];
			}
			else
			{
				Value = DescribeResolution();
			}
			if (GHaveRenderValues && Value != GLastRenderValues[Index])
			{
				Changes += FString::Printf(TEXT("%s%s %s -> %s"), Changes.IsEmpty() ? TEXT("") : TEXT("; "), Name, *GLastRenderValues[Index], *Value);
			}
			GLastRenderValues[Index] = MoveTemp(Value);
		}
		GHaveRenderValues = true;
		return Changes;
	}

	double GetFrameCap()
	{
		static IConsoleVariable* MaxFps = IConsoleManager::Get().FindConsoleVariable(TEXT("t.MaxFPS"));
		return MaxFps ? FMath::Max(0.0f, MaxFps->GetFloat()) : 0.0;
	}
}
