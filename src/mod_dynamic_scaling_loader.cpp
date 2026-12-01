/*
 * mod-dynamic-scaling
 * Script classes live in their own files and are registered from Addmod_dynamic_scalingScripts().
 */

void AddDynamicScalingScripts();
void AddDynamicScalingCommandScripts();
void AddDynamicScalingAddonScripts();
void AddDynamicScalingCooldownScripts();
void AddDynamicScalingDifficultyScripts();

void Addmod_dynamic_scalingScripts()
{
    AddDynamicScalingScripts();
    AddDynamicScalingCommandScripts();
    AddDynamicScalingAddonScripts();
    AddDynamicScalingCooldownScripts();
    AddDynamicScalingDifficultyScripts();
}
