param(
    [switch]$SkipHeadlessD3D9
)
$ErrorActionPreference = 'Stop'
$repo = (Resolve-Path "$PSScriptRoot\..").Path
$msbuild = $env:VS_MSBUILD
if (!$msbuild -or !(Test-Path $msbuild)) {
    $cand = 'F:\Tools\VS2022BT\MSBuild\Current\Bin\MSBuild.exe'
    if (Test-Path $cand) { $msbuild = $cand }
}
if (!$msbuild) {
    $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
    $vs = & $vswhere -latest -version '[16.0,18.0)' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
    if ($vs) { $msbuild = "$vs\MSBuild\Current\Bin\MSBuild.exe" }
}
if (!$msbuild -or !(Test-Path $msbuild)) { throw 'MSBuild with C++ v142 tools is required.' }

& $msbuild "$repo\tests\shadow_bones.vcxproj" /p:Configuration=Release /p:Platform=Win32 /nologo /v:minimal
if ($LASTEXITCODE -ne 0) { throw 'Test build failed.' }
& "$repo\build\tests\shadow_bones.exe"
if ($LASTEXITCODE -ne 0) { throw 'Shadow bone regression tests failed.' }

& $msbuild "$repo\tests\lut_identity.vcxproj" /p:Configuration=Release /p:Platform=Win32 /nologo /v:minimal
if ($LASTEXITCODE -ne 0) { throw 'LUT identity test build failed.' }
Push-Location $repo
try { & "$repo\build\lut-test\lut_identity.exe"; if ($LASTEXITCODE -ne 0) { throw 'LUT identity tests failed.' } } finally { Pop-Location }

& $msbuild "$repo\tests\interior_shadow_math.vcxproj" /p:Configuration=Release /p:Platform=Win32 /nologo /v:minimal
if ($LASTEXITCODE -ne 0) { throw 'Interior shadow math test build failed.' }
& "$repo\build\interior-test\interior_shadow_math.exe"
if ($LASTEXITCODE -ne 0) { throw 'Interior shadow math tests failed.' }

& $msbuild "$repo\tests\point_shadow_schedule.vcxproj" /p:Configuration=Release /p:Platform=Win32 /nologo /v:minimal
if ($LASTEXITCODE -ne 0) { throw 'Point shadow schedule test build failed.' }
& "$repo\build\schedule-test\point_shadow_schedule.exe"
if ($LASTEXITCODE -ne 0) { throw 'Point shadow schedule tests failed.' }

& $msbuild "$repo\tests\frame_stats.vcxproj" /p:Configuration=Release /p:Platform=Win32 /nologo /v:minimal
if ($LASTEXITCODE -ne 0) { throw 'Frame statistics test build failed.' }
& "$repo\build\frame-test\frame_stats.exe"
if ($LASTEXITCODE -ne 0) { throw 'Frame statistics tests failed.' }

& $msbuild "$repo\tests\log_files.vcxproj" /p:Configuration=Release /p:Platform=Win32 /nologo /v:minimal
if ($LASTEXITCODE -ne 0) { throw 'Log file test build failed.' }
& "$repo\build\log-test\log_files.exe"
if ($LASTEXITCODE -ne 0) { throw 'Log file tests failed.' }

& $msbuild "$repo\tests\log_scrub.vcxproj" /p:Configuration=Release /p:Platform=Win32 /nologo /v:minimal
if ($LASTEXITCODE -ne 0) { throw 'Log scrub test build failed.' }
& "$repo\build\scrub-test\log_scrub.exe"
if ($LASTEXITCODE -ne 0) { throw 'Log scrub tests failed.' }

& $msbuild "$repo\tests\effect_selftest.vcxproj" /p:Configuration=Release /p:Platform=Win32 /nologo /v:minimal
if ($LASTEXITCODE -ne 0) { throw 'Effect self-test check build failed.' }
$stOut = & "$repo\build\selftest-test\effect_selftest.exe" "$repo\build\selftest-test" 2>&1
$stRc = $LASTEXITCODE
$stOut | ForEach-Object { Write-Output $_ }
if ($stRc -ne 0) {
    if ($SkipHeadlessD3D9 -and (($stOut -join "`n") -match 'no D3D9 device')) {
        Write-Output 'SKIP: effect_selftest (no D3D9 device in headless session)'
    } else {
        throw 'Effect self-test checks failed.'
    }
}

& $msbuild "$repo\tests\material_rules.vcxproj" /p:Configuration=Release /p:Platform=Win32 /nologo /v:minimal
if ($LASTEXITCODE -ne 0) { throw 'Material rules test build failed.' }
& "$repo\build\material-test\material_rules.exe" "$repo\resource\VegasShaders.materials.txt"
if ($LASTEXITCODE -ne 0) { throw 'Material rules table checks failed.' }

& $msbuild "$repo\tests\flash_rule.vcxproj" /p:Configuration=Release /p:Platform=Win32 /nologo /v:minimal
if ($LASTEXITCODE -ne 0) { throw 'Flash rule test build failed.' }
& "$repo\build\flash-test\flash_rule.exe"
if ($LASTEXITCODE -ne 0) { throw 'Flash rule tests failed.' }

& $msbuild "$repo\tests\setting_changes.vcxproj" /p:Configuration=Release /p:Platform=Win32 /nologo /v:minimal
if ($LASTEXITCODE -ne 0) { throw 'Setting changes test build failed.' }
& "$repo\build\settings-test\setting_changes.exe"
if ($LASTEXITCODE -ne 0) { throw 'Setting changes (SETTING batch rule) tests failed.' }

& $msbuild "$repo\tests\unsaved_settings.vcxproj" /p:Configuration=Release /p:Platform=Win32 /nologo /v:minimal
if ($LASTEXITCODE -ne 0) { throw 'Unsaved settings test build failed.' }
& "$repo\build\unsaved-test\unsaved_settings.exe"
if ($LASTEXITCODE -ne 0) { throw 'Unsaved settings (menu marks) tests failed.' }

& $msbuild "$repo\tests\physsky_model.vcxproj" /p:Configuration=Release /p:Platform=Win32 /nologo /v:minimal
if ($LASTEXITCODE -ne 0) { throw 'PhysSky model test build failed.' }
& "$repo\build\physsky-model\physsky_model.exe"
if ($LASTEXITCODE -ne 0) { throw 'PhysSky model tests failed.' }

& $msbuild "$repo\tests\rr_rect_plan.vcxproj" /p:Configuration=Release /p:Platform=Win32 /nologo /v:minimal
if ($LASTEXITCODE -ne 0) { throw 'RrRectPlan test build failed.' }
& "$repo\build\tests\rr_rect_plan.exe"
if ($LASTEXITCODE -ne 0) { throw 'RrRectPlan tests failed.' }

& $msbuild "$repo\tests\refl_material_rule.vcxproj" /p:Configuration=Release /p:Platform=Win32 /nologo /v:minimal
if ($LASTEXITCODE -ne 0) { throw 'ReflMaterialRule test build failed.' }
& "$repo\build\tests\refl_material_rule.exe"
if ($LASTEXITCODE -ne 0) { throw 'ReflMaterialRule tests failed.' }

& $msbuild "$repo\tests\dxvk_prefs_name.vcxproj" /p:Configuration=Release /p:Platform=Win32 /nologo /v:minimal
if ($LASTEXITCODE -ne 0) { throw 'DxvkPrefsName test build failed.' }
New-Item -ItemType Directory -Force -Path "F:\VS-scratch\dxvk_prefs_test" | Out-Null
& "$repo\build\tests\dxvk_prefs_name.exe" "F:\VS-scratch\dxvk_prefs_test"
if ($LASTEXITCODE -ne 0) { throw 'DxvkPrefsName tests failed.' }

& $msbuild "$repo\tests\stale_preset_values.vcxproj" /p:Configuration=Release /p:Platform=Win32 /nologo /v:minimal
if ($LASTEXITCODE -ne 0) { throw 'StalePresetValues test build failed.' }
& "$repo\build\tests\stale_preset_values.exe"
if ($LASTEXITCODE -ne 0) { throw 'StalePresetValues tests failed.' }

& $msbuild "$repo\tests\renderscale_guard_rule.vcxproj" /p:Configuration=Release /p:Platform=Win32 /nologo /v:minimal
if ($LASTEXITCODE -ne 0) { throw 'RenderScaleGuardRule test build failed.' }
& "$repo\build\tests\renderscale_guard_rule.exe"
if ($LASTEXITCODE -ne 0) { throw 'RenderScaleGuardRule tests failed.' }

& $msbuild "$repo\tests\audit_stability_tests.vcxproj" /p:Configuration=Release /p:Platform=Win32 /nologo /v:minimal
if ($LASTEXITCODE -ne 0) { throw 'AuditStabilityTests build failed.' }
& "$repo\build\tests\audit_stability_tests.exe"
if ($LASTEXITCODE -ne 0) { throw 'AuditStabilityTests failed.' }

$pyChecks = @(
    @('tools\defaults_tool.py', @('check', '.')),
    @('tests\stale_preset_values_check.py', @()),
    @('tools\check_menu_notes.py', @()),
    @('tools\check_renderscale_uv.py', @()),
    @('tools\check_shader_nans.py', @()),
    @('tools\check_vulkan_abi.py', @()),
    @('tools\check_sm3_headroom.py', @()),
    @('tools\check_d3d9_hygiene.py', @()),
    @('tools\check_material_payload.py', @())
)
Push-Location $repo
try {
    foreach ($item in $pyChecks) {
        $script = $item[0]
        $sargs = $item[1]
        py -3.10 -I $script @sargs
        if ($LASTEXITCODE -ne 0) { throw "Python check failed: $script" }
    }
} finally {
    Pop-Location
}

if (!$SkipHeadlessD3D9) {
    & $msbuild "$repo\tests\glow_preview.vcxproj" /p:Configuration=Release /p:Platform=Win32 /nologo /v:minimal
    if ($LASTEXITCODE -ne 0) { throw 'Glow preview build failed.' }
    & $msbuild "$repo\tests\ssr_preview.vcxproj" /p:Configuration=Release /p:Platform=Win32 /nologo /v:minimal
    if ($LASTEXITCODE -ne 0) { throw 'SSR preview build failed.' }
}
