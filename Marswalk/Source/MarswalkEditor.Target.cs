using UnrealBuildTool;

public class MarswalkEditorTarget : TargetRules
{
	public MarswalkEditorTarget(TargetInfo Target) : base(Target)
	{
		Type = TargetType.Editor;
		DefaultBuildSettings = BuildSettingsVersion.Latest;
		IncludeOrderVersion = EngineIncludeOrderVersion.Latest;
		ExtraModuleNames.Add("Marswalk");
	}
}
