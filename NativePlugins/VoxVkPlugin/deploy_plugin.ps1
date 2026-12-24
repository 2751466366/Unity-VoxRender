<#
.SYNOPSIS
    Deploy the freshly built VoxVkPlugin.dll (+ voxel_pathtracing.spv) into Assets/Plugins/x86_64.

.DESCRIPTION
    已加载的 native plugin 在 Unity 编辑器生命周期内会一直被映射（文件被锁），
    因此必须**先退出 Unity** 才能覆盖 DLL。本脚本会等待 Unity 进程退出后再拷贝。

    Vulkan 后端需要两个文件同时就位：
      - VoxVkPlugin.dll          （RT + NGX DLSS 同一个 DLL）
      - voxel_pathtracing.spv    （由 build_shaders.ps1 产出；插件按 DLL 同目录查找）
    .spv 缺失时插件会 SetMessage 并置 RT_STATE_INIT_FAILED，不会崩 Unity，但会回退 compute。

.EXAMPLE
    powershell -ExecutionPolicy Bypass -File deploy_plugin.ps1
#>

$ErrorActionPreference = 'Stop'

$root = Split-Path -Parent $MyInvocation.MyCommand.Definition
$dir  = Join-Path $root '..\..\Assets\Plugins\x86_64'

$dllSrc = Join-Path $root 'build\x64\Release\VoxVkPlugin.dll'
$dllDst = Join-Path $dir  'VoxVkPlugin.dll'

# SPIR-V 由 build_shaders.ps1 直接落到 Assets 目录，这里只搬运 build/ 下的副本
# 作为「产物存在性」校验，避免出现“DLL 部署了但 shader 是上一次的”这种静默错配。
$spvSrc = Join-Path $root 'build\voxel_pathtracing.spv'
$spvDst = Join-Path $dir  'voxel_pathtracing.spv'
$postSpvSrc = Join-Path $root 'build\voxel_post.spv'
$postSpvDst = Join-Path $dir  'voxel_post.spv'

if (-not (Test-Path $dllSrc)) {
    Write-Error "Build output not found: $dllSrc  (run build_plugin.ps1 first)"
}
if (-not (Test-Path $spvSrc)) {
    Write-Error "SPIR-V not found: $spvSrc  (run build_shaders.ps1 first)"
}
if (-not (Test-Path $postSpvSrc)) {
    Write-Error "SPIR-V not found: $postSpvSrc  (run build_shaders.ps1 first)"
}
if (-not (Test-Path $dir)) { New-Item -ItemType Directory -Force -Path $dir | Out-Null }

$unity = Get-Process -Name Unity -ErrorAction SilentlyContinue
if ($unity) {
    Write-Host "Unity is running (PID $($unity.Id -join ', '))." -ForegroundColor Yellow
    Write-Host "Waiting for Unity to exit - please close the Unity editor..." -ForegroundColor Cyan
    while (Get-Process -Name Unity -ErrorAction SilentlyContinue) { Start-Sleep -Seconds 2 }
}

Copy-Item $dllSrc $dllDst -Force
Copy-Item $spvSrc $spvDst -Force
Copy-Item $postSpvSrc $postSpvDst -Force

$dll = Get-Item $dllDst
$spv = Get-Item $spvDst
$postSpv = Get-Item $postSpvDst
Write-Host "Deployed: $dllDst ($($dll.Length) bytes)" -ForegroundColor Green
Write-Host "Deployed: $spvDst ($($spv.Length) bytes)" -ForegroundColor Green
Write-Host "Deployed: $postSpvDst ($($postSpv.Length) bytes)" -ForegroundColor Green
Write-Host ""
Write-Host "提示：Assets/Plugins/x86_64 下的 .meta 必须已存在（首次部署时脚本不会生成），" -ForegroundColor Cyan
Write-Host "      缺 meta 会让 Unity 把 DLL 当成普通资源、不加载为 native plugin。" -ForegroundColor Cyan
