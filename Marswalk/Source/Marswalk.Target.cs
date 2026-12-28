using UnrealBuildTool;

public class MarswalkTarget : TargetRules
{
	public MarswalkTarget(TargetInfo Target) : base(Target)
	{
		Type = TargetType.Game;
		DefaultBuildSettings = BuildSettingsVersion.Latest;
		IncludeOrderVersion = EngineIncludeOrderVersion.Latest;
		ExtraModuleNames.Add("Marswalk");
	}
}
