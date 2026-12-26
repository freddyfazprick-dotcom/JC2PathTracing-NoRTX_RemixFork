using UnrealBuildTool;

public class HNFX : ModuleRules
{
	public HNFX(TargetInfo Target)
	{
		PrivateDependencyModuleNames.AddRange(new string[] { "Core", "CoreUObject", "Engine", "InputCore", "RHI", "RenderCore", "Renderer" });

		// HnfxRender.cpp includes the Windows headers; keep them away from the other files.
		bFasterWithoutUnity = true;
	}
}
