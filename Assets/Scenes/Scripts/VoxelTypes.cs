using System.Runtime.InteropServices;
using UnityEngine;

/// <summary>
/// 体素元素：扁平数组下标即 id，16B。
/// worldPos 为体素最小角（scene-space 整数，scale 已剥离）；
/// 体素占据 [worldPos, worldPos+(1,1,1)]，最大角=最小角+1，全程整数。
/// </summary>
[System.Serializable]
public struct VoxelElement
{
    public Vector3Int worldPos;       // 体素最小角, scene-space 整数, scale 已剥离
    public int        materialIndex;  // 指向 VoxAsset.materialElements (0-based)；< 0 = 墓碑（已删除）
}

/// <summary>
/// CPU 体素射线拾取命中结果（见 VoxelWorld.Raycast）。
/// </summary>
public struct VoxelHit
{
    public Vector3Int scenePos;       // 命中体素最小角（scene-space 整数）
    public Vector3Int normal;         // 命中面法线（指向体素外侧的整数轴）
    public int        materialIndex;  // 命中体素材质
}

/// <summary>材质类型枚举，对应 GPU 着色器中的着色分支。</summary>
public enum MaterialType { Diffuse, Metal, Glass, Emissive, Cloud, Blend }

/// <summary>
/// 材质元素：48B，≤256 项/资产，GPU StructuredBuffer 直传。
/// 使用 Explicit Layout 保证与 HLSL 对齐一致。
/// </summary>
[System.Serializable]
[StructLayout(LayoutKind.Explicit, Size = 48)] // 3×float4, GPU 对齐
public struct MaterialElement
{
    [FieldOffset(0)]  public float type;      // 0=Diffuse, 1=Metal, 2=Glass, 3=Emissive, 4=Cloud, 5=Blend
    [FieldOffset(4)]  public float weight, rough, spec;
    [FieldOffset(16)] public float ior, att, flux, _pad0;
    [FieldOffset(32)] public Color color;     // palette RGBA (A=透明度)
}
