// Ground-truth test driver for a rendering game (dev builds only, TICKPROFILER_DEV_COMMANDS=1).
//
// TickProfiler.DevStages [quit] waits for a game world, then runs fixed stages that each change one known load
// (render-thread work, render resolution with the upscaler off, a frame cap, game-thread work, a render flush nested
// in the world tick, the local chat command, a line through the game's own console, one stall). Each stage start is a mark in marks.csv, so the collector's
// own files can be checked stage by stage. With "quit" the game exits after the last stage. The render settings the
// stages change are put back afterwards.

#include "CoreMinimal.h"

#if TICKPROFILER_DEV_COMMANDS

#include "Containers/Ticker.h"
#include "Engine/Engine.h"
#include "Engine/World.h"
#include "HAL/IConsoleManager.h"
#include "TPClient.h"
#include "TPCollector.h"
#include "TPCore.h"

using namespace TickProfiler;

#define STAGES_LOG(Format, ...) UE_LOG(LogTickProfiler, Display, Format, ##__VA_ARGS__)

namespace
{
	struct FStage
	{
		const TCHAR* Name;
		double Seconds;
		const TCHAR* Commands; // ';'-separated, run when the stage starts
	};

	// Each stage changes one thing; the expected effects are written down (CHANGELOG.internal.md) before a run.
	const FStage GStages[] = {
		{TEXT("settle"), 45.0, TEXT("")},
		{TEXT("base"), 20.0, TEXT("")},
		{TEXT("rbusy8"), 20.0, TEXT("TickProfiler.DevRenderBusy 8")},
		{TEXT("gpu100"), 20.0, TEXT("TickProfiler.DevRenderBusy 0;r.NGX.DLSS.Enable 0;r.ScreenPercentage 100")},
		// 200% is TAA's upper limit (kMaxTAAUpsampleResolutionFraction). 150% left the GPU idle in the 1280x720 test window.
		{TEXT("gpu200"), 20.0, TEXT("r.ScreenPercentage 200")},
		{TEXT("fps20"), 20.0, TEXT("r.ScreenPercentage 100;t.MaxFPS 20")},
		{TEXT("busy10"), 20.0, TEXT("t.MaxFPS 0;TickProfiler.DevBusy 10")},
		{TEXT("nested"), 6.0, TEXT("TickProfiler.DevBusy 0;TickProfiler.DevNestedFlush 50")},
		{TEXT("chat"), 4.0, TEXT("TickProfiler.DevLocalChat /perf client mark stage-driver chat test")},
		// The game's own console path (what Enter does in the in-game console), not GEngine->Exec.
		{TEXT("console"), 4.0, TEXT("TickProfiler.DevConsoleLine TickProfiler.Mark stage-driver console test")},
		{TEXT("stall"), 6.0, TEXT("TickProfiler.DevStall 500")},
	};
	constexpr int32 NumStages = UE_ARRAY_COUNT(GStages);

	/** Settings the stages change; their starting values are put back at the end. */
	const TCHAR* const GRestoreCvars[] = {TEXT("r.ScreenPercentage"), TEXT("t.MaxFPS"), TEXT("r.NGX.DLSS.Enable")};

	class FDevStages
	{
	public:
		static FDevStages& Get()
		{
			static FDevStages Driver;
			return Driver;
		}

		void Start(const bool bInQuit, FOutputDevice& Ar)
		{
			if (!Client::IsActive())
			{
				Ar.Log(TEXT("The stage driver needs a rendering game."));
				return;
			}
			if (bRunning)
			{
				Ar.Log(TEXT("The stage driver is already running."));
				return;
			}
			bQuit = bInQuit;
			bRunning = true;
			StartSeconds = FPlatformTime::Seconds();
			StageIndex = -1;
			FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateRaw(this, &FDevStages::Tick), 0.0f);
			STAGES_LOG(TEXT("[stages] START quit=%d, waiting for a game world"), bQuit ? 1 : 0);
		}

	private:
		static void LogCvars(const TCHAR* When)
		{
			static const TCHAR* Names[] = {
				TEXT("r.ScreenPercentage"), TEXT("t.MaxFPS"), TEXT("r.VSync"), TEXT("r.NGX.DLSS.Enable"), TEXT("r.AntiAliasingMethod"),
			};
			FString Text;
			for (const TCHAR* Name : Names)
			{
				const IConsoleVariable* Var = IConsoleManager::Get().FindConsoleVariable(Name);
				Text += FString::Printf(TEXT(" %s=%s"), Name, Var ? *Var->GetString() : TEXT("(none)"));
			}
			STAGES_LOG(TEXT("[stages] cvars at %s:%s"), When, *Text);
		}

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

		// Core ticker: runs inside the frame, so a stall lands in a timed frame.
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
					STAGES_LOG(TEXT("[stages] game world %s after %.1f s"), *World->GetMapName(), Now - StartSeconds);
					// The starting values are read once the game has applied its own settings to the world.
					Saved.Reset();
					for (const TCHAR* Name : GRestoreCvars)
					{
						if (const IConsoleVariable* Var = IConsoleManager::Get().FindConsoleVariable(Name))
						{
							Saved.Add(Name, Var->GetString());
						}
					}
					BeginStage(0, Now);
				}
				else if (Now - StartSeconds > 600.0)
				{
					STAGES_LOG(TEXT("[stages] FAIL: no game world within 600 s"));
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

		void Exec(const FString& Commands) const
		{
			TArray<FString> List;
			Commands.ParseIntoArray(List, TEXT(";"));
			for (const FString& Command : List)
			{
				GEngine->Exec(GameWorld.Get(), *Command);
			}
		}

		void BeginStage(const int32 Index, const double Now)
		{
			StageIndex = Index;
			StageStart = Now;
			const FStage& Stage = GStages[Index];
			FCollector::Get().Mark(FString::Printf(TEXT("stage %s"), Stage.Name), TEXT("dev"));
			STAGES_LOG(TEXT("[stages] STAGE %s (%.0f s): %s"), Stage.Name, Stage.Seconds, Stage.Commands);
			Exec(Stage.Commands);
			LogCvars(Stage.Name);
		}

		void Finish()
		{
			bRunning = false;
			Exec(TEXT("TickProfiler.DevBusy 0;TickProfiler.DevRenderBusy 0"));
			for (const TPair<FString, FString>& Pair : Saved)
			{
				if (IConsoleVariable* Var = IConsoleManager::Get().FindConsoleVariable(*Pair.Key))
				{
					Var->Set(*Pair.Value, ECVF_SetByConsole);
				}
			}
			LogCvars(TEXT("end (restored)"));
			FCollector::Get().Mark(TEXT("stages done"), TEXT("dev"));
			STAGES_LOG(TEXT("[stages] DONE"));
			if (bQuit)
			{
				FPlatformMisc::RequestExit(false, TEXT("TickProfiler stage driver"));
			}
		}

		bool bRunning = false;
		bool bQuit = false;
		double StartSeconds = 0.0;
		double StageStart = 0.0;
		int32 StageIndex = -1;
		TWeakObjectPtr<UWorld> GameWorld;
		TMap<FString, FString> Saved;
	};

	FAutoConsoleCommandWithWorldArgsAndOutputDevice GDevStagesCommand(
		TEXT("TickProfiler.DevStages"),
		TEXT("[dev] TickProfiler.DevStages [quit] - waits for a game world, runs the ground-truth stages (marks in marks.csv); quit exits the game afterwards."),
		FConsoleCommandWithWorldArgsAndOutputDeviceDelegate::CreateLambda([](const TArray<FString>& Args, UWorld*, FOutputDevice& Ar)
		{
			const bool bQuit = Args.Num() >= 1 && Args[0].Equals(TEXT("quit"), ESearchCase::IgnoreCase);
			FDevStages::Get().Start(bQuit, Ar);
		}));
}

#endif // TICKPROFILER_DEV_COMMANDS
