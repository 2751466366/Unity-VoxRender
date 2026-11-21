# =============================================================================
#  build_shaders.ps1 — 把 voxel_pathtracing.hlsl 编成 Vulkan SPIR-V
#
#  关键点（都是实测踩过的）：
#    1. 必须用 Vulkan SDK 自带的 dxc：Windows SDK 里那份没有 SPIR-V 后端，
#       会报 "unknown SPIR-V target environment"。PATH 里常有 Windows SDK 的
#       dxc 排在前面，所以这里显式用 $env:VULKAN_SDK\Bin\dxc.exe。
#    2. -fspv-target-env=vulkan1.2 必须显式给：不给会报
#       "Vulkan 1.1 with SPIR-V 1.4 is required for Raytracing but not permitted to use"。
#    3. PowerShell 直接写 `-fspv-target-env=vulkan1.2` 会被参数解析吃掉 ".2"，
#       变成 "vulkan1"。必须用参数数组 `& $dxc @args` 传。
#    4. binding 映射靠 -fvk-*-shift，HLSL 源码零改动：
#         t0..t7 → 0..7   u0..u5 → 8..13   s0 → 14   b0 → 15（全在 set 0）
#    5. 编完必须过一遍 spirv-val；退出码非 0 就是构建失败。
# =============================================================================

$ErrorActionPreference = 'Stop'

$root      = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)   # 工程根（Assets 的父目录）
$shaderDir = Join-Path $PSScriptRoot 'shaders'
$src       = Join-Path $shaderDir 'voxel_pathtracing.hlsl'

if (-not $env:VULKAN_SDK) {
    $fallback = 'C:\VulkanSDK\1.4.328.1'
    if (Test-Path $fallback) { $env:VULKAN_SDK = $fallback }
    else { throw "VULKAN_SDK 未设置且回退路径不存在：$fallback" }
}

$dxc       = Join-Path $env:VULKAN_SDK 'Bin\dxc.exe'
$spirvVal  = Join-Path $env:VULKAN_SDK 'Bin\spirv-val.exe'
if (-not (Test-Path $dxc))      { throw "找不到 dxc：$dxc" }
if (-not (Test-Path $spirvVal)) { throw "找不到 spirv-val：$spirvVal" }

$out1 = Join-Path $PSScriptRoot 'build\voxel_pathtracing.spv'
$out2 = Join-Path $root 'Assets\Plugins\x86_64\voxel_pathtracing.spv'
New-Item -ItemType Directory -Force -Path (Split-Path -Parent $out1) | Out-Null

Write-Host "dxc: $dxc"
& $dxc --version

$args = @(
    '-T', 'lib_6_3',
    '-spirv',
    '-fspv-target-env=vulkan1.2',
    '-fvk-t-shift', '0', '0',
    '-fvk-u-shift', '8', '0',
    '-fvk-s-shift', '14', '0',
    '-fvk-b-shift', '15', '0',
    '-Qstrip_debug',
    # ⚠ -Qstrip_reflect 与 -spirv 互斥（dxc 直接报错），别加
    '-I', $shaderDir,
    '-Fo', $out1,
    $src
)

& $dxc @args
if ($LASTEXITCODE -ne 0) { throw "dxc 编译失败，退出码 $LASTEXITCODE" }

& $spirvVal --target-env vulkan1.2 $out1
if ($LASTEXITCODE -ne 0) { throw "spirv-val 校验失败，退出码 $LASTEXITCODE" }

New-Item -ItemType Directory -Force -Path (Split-Path -Parent $out2) | Out-Null
Copy-Item -Force $out1 $out2

$bytes = (Get-Item $out1).Length
Write-Host "OK: $out1 ($bytes 字节)"
Write-Host "OK: $out2"
