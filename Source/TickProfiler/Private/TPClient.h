// Data that only a rendering game has (single player, listen host, a player's own copy): the engine's per-thread and
// GPU frame times, shader (PSO) creation hitches, GPU memory, render settings, and the local "/perf client" chat
// command. Nothing here runs on a dedicated server. The frame-stage hooks (render wait, Slate, viewport draw,
// blocking loads, render flushes) are installed by FTickProfilerHooks.
#pragma once

#include "CoreMinimal.h"

class FJsonObject;

namespace TickProfiler::Client
{
	/** True in a game that renders; false on a dedicated server or with -nullrhi. */
	bool IsActive();

	/** Module startup: binds the local chat command. */
	void Startup();
	/** Game thread, when the data session starts: GPU memory adapter and the shader-hitch log. */
	void OnSessionStart(bool bShaderHitchLog);
	/** Turns the engine's per-hitch PSO log lines (LogPSOHitching, Verbose) on or off and starts counting them. */
	void SetShaderHitchLog(bool bEnabled);

	struct FFrameTimes
	{
		double GameMs = 0.0;
		double RenderMs = 0.0;
		double RhiMs = 0.0;
		double GpuMs = 0.0;
	};
	/** The engine's latest finished per-thread and GPU frame times. The render side trails the game thread by 1-2 frames. */
	FFrameTimes ReadFrameTimes();

	/** Shader (PSO) creation hitch lines since the last call and the longest one. Overlapping creations each count once; their times must not be added up. */
	void DrainShaderHitches(uint32& OutCount, double& OutMaxMs);

	/** Local GPU memory in MB as the driver reports it to this process (-1 if unknown). Any thread. */
	void QueryGpuMemory(double& OutUsedMb, double& OutBudgetMb);

	/** RHI, adapter, driver, resolution, window mode and the render settings that change frame cost. */
	void DescribeRender(FJsonObject& Out);
	/** Render settings changed since the last call, as "name old -> new; ..." (empty if none). Game thread. */
	FString CheckRenderSettings();
	/** t.MaxFPS (0 = no cap). */
	double GetFrameCap();
}
