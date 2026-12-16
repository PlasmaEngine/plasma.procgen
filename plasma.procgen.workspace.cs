// #pl-version 1

using PlasmaBuild.Core.Configuration;
using PlasmaBuild.Core.Rules;

public class PlasmaProcGenWorkspace : WorkspaceRules
{
    public PlasmaProcGenWorkspace(BuildContext context) : base(context)
    {
        TargetNames.Add("ProcGenPlugin");

        // Android builds the runtime plugin only.
        if (context.Platform != TargetPlatform.Android)
        {
            TargetNames.Add("EditorPluginProcGen");
        }
    }
}
