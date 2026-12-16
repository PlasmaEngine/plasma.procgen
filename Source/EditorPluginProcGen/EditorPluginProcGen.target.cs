using PlasmaBuild.Core.Configuration;
using PlasmaBuild.Core.Rules;

public class EditorPluginProcGenTarget : TargetRules
{
    public EditorPluginProcGenTarget(BuildContext context) : base(context)
    {
        Type = TargetType.SharedLibrary;
        OutputName = "plEditorPluginProcGen";
        OutputDirectory = PlasmaPackageSdk.PackageBinaryDirectory(context);
        UsePCHFiles = true;
        UseUnityBuild = true;
        UseAdaptiveUnityBuild = true;
        UseIncrementalLinking = true;
        TargetDependencies.Add("ProcGenPlugin");

        // Editor plugins load only into the editor, so an Android build of the package is its runtime plugins alone.
        SupportedPlatforms.Remove(TargetPlatform.Android);
        Enabled = context.Platform != TargetPlatform.Android;
        DisabledReason = "Editor plugins are built for the editor's platform only; build the runtime targets for Android.";

        ExtraModules.Add("EditorPluginProcGenModule");
    }
}
