# =============================================================================
#  build_plugin.ps1 — 一键构建 VoxVkPlugin.dll（Vulkan 光追 + NGX DLSS 后端）
#
#  包含两部分：
#    - VoxVkPlugin.vcxproj：DLL 本体（Vulkan 光追 + 内置 NGX DLSS）
#    - build_shaders.ps1：把 shaders\voxel_pathtracing.hlsl 编成 SPIR-V
#      （-Shader 开关可顺手跑一遍）。
#    - Vulkan SDK 路径在 vcxproj 里有三级回退（$(VULKAN_SDK) → 1.4.328.1 → 报错），
#      本脚本只负责把环境变量补上，让两边的定位逻辑一致。
#
#  用法：
#    powershell -ExecutionPolicy Bypass -File build_plugin.ps1
#    powershell -ExecutionPolicy Bypass -File build_plugin.ps1 -Shader
#    powershell -ExecutionPolicy Bypass -File build_plugin.ps1 -Configuration Debug
# =============================================================================

param(
    [ValidateSet('Release', 'Debug')]
    [string] $Configuration = 'Release',

    # 顺手重建 SPIR-V（HLSL 改过时才需要）
    [switch] $Shader,

    # 构建完立即部署到 Assets/Plugins/x86_64（会先等 Unity 退出）
    [switch] $Deploy
)

$ErrorActionPreference = 'Stop'

$root = Split-Path -Parent $MyInvocation.MyCommand.Definition
$proj = Join-Path $root 'VoxVkPlugin.vcxproj'

# ---- 1. Vulkan SDK（与 vcxproj 内的回退顺序保持一致）----
if (-not $env:VULKAN_SDK) {
    $fallback = 'C:\VulkanSDK\1.4.328.1'
    if (Test-Path $fallback) { $env:VULKAN_SDK = $fallback }
    else { throw "VULKAN_SDK 未设置且回退路径不存在：$fallback" }
}
Write-Host "VULKAN_SDK = $env:VULKAN_SDK"

# ---- 2. 定位 MSBuild（不依赖 vswhere：优先用 VS 安装目录，找不到再查 PATH）----
$msbuild = $null
foreach ($cand in @(
    'D:\VisualStudio\IDE\MSBuild\Current\Bin\MSBuild.exe',
    'C:\Program Files\Microsoft Visual Studio\2022\Community\MSBuild\Current\Bin\MSBuild.exe',
    'C:\Program Files\Microsoft Visual Studio\2022\Professional\MSBuild\Current\Bin\MSBuild.exe',
    'C:\Program Files\Microsoft Visual Studio\2022\Enterprise\MSBuild\Current\Bin\MSBuild.exe',
    'C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\MSBuild\Current\Bin\MSBuild.exe'
)) {
    if (Test-Path $cand) { $msbuild = $cand; break }
}
if (-not $msbuild) {
    $cmd = Get-Command MSBuild.exe -ErrorAction SilentlyContinue
    if ($cmd) { $msbuild = $cmd.Source }
}
if (-not $msbuild) { throw "找不到 MSBuild.exe（装 VS2022 或用 Developer PowerShell）" }
Write-Host "MSBuild    = $msbuild"

# ---- 3. 编译 ----
& $msbuild $proj /p:Configuration=$Configuration /p:Platform=x64 /nologo /v:m
if ($LASTEXITCODE -ne 0) { throw "msbuild 失败，退出码 $LASTEXITCODE" }

$dll = Join-Path $root "build\x64\$Configuration\VoxVkPlugin.dll"
if (-not (Test-Path $dll)) { throw "构建产物不存在：$dll" }
Write-Host ("OK: {0} ({1} 字节)" -f $dll, (Get-Item $dll).Length) -ForegroundColor Green

# ---- 4. 可选：重建 SPIR-V ----
if ($Shader) {
    $shaderScript = Join-Path $root 'build_shaders.ps1'
    if (-not (Test-Path $shaderScript)) { throw "找不到着色器脚本：$shaderScript" }
    & powershell -ExecutionPolicy Bypass -File $shaderScript
    if ($LASTEXITCODE -ne 0) { throw "着色器构建失败，退出码 $LASTEXITCODE" }
}

# ---- 5. 可选：部署 ----
if ($Deploy) {
    & powershell -ExecutionPolicy Bypass -File (Join-Path $root 'deploy_plugin.ps1')
    if ($LASTEXITCODE -ne 0) { throw "部署失败，退出码 $LASTEXITCODE" }
}

Write-Host ""
Write-Host "下一步：" -ForegroundColor Cyan
Write-Host "  1) 关闭 Unity（DLL 被映射，必须先退出）"
Write-Host "  2) powershell -ExecutionPolicy Bypass -File deploy_plugin.ps1"
Write-Host "  3) 重开 Unity；Console 里应看到「[VoxBackend] 图形 API=Vulkan, RT 后端=Vulkan」"
