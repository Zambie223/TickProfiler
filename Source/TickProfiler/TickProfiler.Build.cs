using UnrealBuildTool;

public class TickProfiler : ModuleRules
{
	public TickProfiler(ReadOnlyTargetRules Target) : base(Target)
	{
		PCHUsage = PCHUsageMode.UseExplicitOrSharedPCHs;
		CppStandard = CppStandardVersion.Cpp20;

		// FactoryGame transitive dependencies (the subset this mod's headers pull in).
		PublicDependencyModuleNames.AddRange(new string[] {
			"Core", "CoreUObject",
			"Engine",
			"DeveloperSettings",
			"PhysicsCore",
			"InputCore",
			"GeometryCollectionEngine",
			"AnimGraphRuntime",
			"AssetRegistry",
			"NavigationSystem",
			"AIModule",
			"GameplayTasks",
			"SlateCore", "Slate", "UMG",
			"RenderCore",
			"CinematicCamera",
			"Foliage",
			"EnhancedInput",
			"NetCore",
			"GameplayTags",
			"Json", "JsonUtilities"
		});

		// Header stubs
		PublicDependencyModuleNames.AddRange(new string[] {
			"DummyHeaders",
		});

		if (Target.Type == TargetRules.TargetType.Editor) {
			PublicDependencyModuleNames.AddRange(new string[] {"AnimGraph"});
		}
		PublicDependencyModuleNames.AddRange(new string[] {"FactoryGame", "SML"});

		PrivateDependencyModuleNames.AddRange(new string[] {
			"Projects", // IPluginManager, for the mod's own version
		});

		// Development aids: busy/stall test commands and the client probe. false for every public release.
		const bool DevCommands = true;
		PublicDefinitions.Add("TICKPROFILER_DEV_COMMANDS=" + (DevCommands ? "1" : "0"));
		if (DevCommands) {
			// The client probe (TPClientProbe.cpp) reads RHI globals and the DXGI memory budget.
			PrivateDependencyModuleNames.Add("RHI");
			if (Target.Platform == UnrealTargetPlatform.Win64) {
				PublicSystemLibraries.Add("dxgi.lib");
			}
		}
	}
}
