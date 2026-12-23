using UnityEngine;

/// <summary>
/// 场景中的一条 VOX 放置声明。纯数据组件 —— 不决定加载时机，由 <see cref="VoxScene"/> 统一驱动。
///
/// 最终世界变换（三层合成）：
///   worldRot   = 根旋转 · Euler90(localEuler90)
///   worldVoxel = 锚点 + worldRot · (局部体素 − 轴心)
///
/// localPosition 是「这块在根局部空间里占的 AABB 最小角」，随根节点整体刚性旋转，
/// 旋转 0/90/180/270 语义一致（转 90° 后它依然是那块的最小角）。
///
/// 其中「模型空间」那一层（.vox 内部 nTRN/nGRP/nSHP 的分块位置与旋转）已在解析时烘进局部坐标。
///
/// 根节点：同一 GameObject 或任一祖先上的 <see cref="VoxScene"/>。
/// 如果所在层级没有 VoxScene，则回退到旧行为：以自身 Transform 为根，按 loadOnStart 自己加载。
/// </summary>
public class VoxModel : MonoBehaviour
{
    [Header("Vox File")]
    [Tooltip("相对工程根目录的路径，如 Assets/Scenes/Vox/castle.vox")]
    public string voxFilePath = "Assets/Scenes/Vox/castle.vox";

    [Header("Placement (相对根节点，自动强制对齐)")]
    [Tooltip("放置后占地的 AABB 最小角（整数格）；旋转 90° 后仍是占地最小角")]
    public Vector3Int localPosition = Vector3Int.zero;

    [Tooltip("相对根节点的旋转；非 90° 倍数会被强制吸附")]
    public Vector3Int localEuler90 = Vector3Int.zero;

    [Tooltip("取消勾选可临时不把这条放进场景")]
    public bool active = true;

    [Header("兼容字段")]
    [Tooltip("体素世界缩放。由 VoxScene 统一读取；没有 VoxScene 时取首个已加载 VoxModel 的值")]
    public float voxelScale = 1f;

    [Tooltip("仅在所在层级没有 VoxScene 时生效：Start 时自己加载")]
    public bool loadOnStart = true;

    [Header("Runtime (只读)")]
    [Tooltip("当前使用的源句柄，-1 表示未参与加载。同一路径的多个实例共享同一句柄")]
    [SerializeField, HideInInspector] private int handle = -1;

    /// <summary>当前源句柄，-1 表示未加载。外部脚本可据此访问 VoxDataProvider 的源数据。</summary>
    public int Handle => handle;

    void Start()
    {
        if (!loadOnStart || !active) return;
        if (VoxScene.FindDriverFor(this) != null) return;   // 由 VoxScene 统一 Bake，自己不抢跑
        LoadStandalone();
    }

    /// <summary>
    /// 旧行为：以自身 Transform 为根加载。轴心用包围盒最小角，对 bounds.min=(0,0,0) 的单模型 .vox
    /// 与改造前完全等价。VoxScene 管理的实例不需要调用这里。
    /// </summary>
    [ContextMenu("Load Vox File")]
    public void LoadStandalone()
    {
        if (handle >= 0) return;

        // 已经有 VoxScene 驱动时不允许单独加载，否则同一条声明会被放两次
        if (VoxScene.FindDriverFor(this) != null)
        {
            Debug.LogWarning($"[VoxModel] '{name}' 由 VoxScene 统一管理，请对其右键菜单 Bake，而不是单独 Load");
            return;
        }

        var provider = VoxDataProvider.Instance;
        if (provider == null) provider = FindObjectOfType<VoxDataProvider>();
        if (provider == null)
        {
            Debug.LogError("[VoxModel] 场景中未找到 VoxDataProvider，请先在场景挂载该组件。");
            return;
        }

        var src = provider.GetOrParseSource(voxFilePath);
        if (src == null) return;

        string label = "[VoxModel] " + name;

        // 强制对齐：位置取整、旋转吸附到 90° 倍数、缩放必须为 1
        Vector3Int rootPos = VoxAlign.ToIntegerPosition(transform.position, label);
        Quaternion rootRot = VoxAlign.ToSnappedRotation(transform.rotation, label);
        VoxAlign.ValidateScale(transform.lossyScale, label);

        Quaternion    entryRot = VoxAlign.Euler90ToRotation(localEuler90, label);
        Quaternion    worldRot = rootRot * entryRot;
        Vector3Int    pivot    = src.bounds.min;

        // localPosition 是「在根局部空间里占的 AABB 最小角」，随根节点刚性旋转。
        // AABB 最小角是盒子角、不能当点直接旋转（转 90° 后会换到另一个角，差额是该轴尺寸），
        // 所以先把轴心回退到「旋转后落在最小角的那个角」，再按点旋转。
        Vector3Int pivotRoot = localPosition - VoxAlign.RotatedMinOffset(entryRot, src.bounds.size);
        Vector3Int anchor    = rootPos + VoxAlign.Round(rootRot * (Vector3)pivotRoot);
        Vector3Int relMin, relMax;
        VoxAlign.RotatedVoxelBounds(worldRot, src.bounds.size, out relMin, out relMax);
        Vector3Int worldMin  = anchor + relMin;
        Vector3Int worldMax  = anchor + relMax;

        provider.EmitPlacement(src, anchor, worldRot, pivot, provider.voxelElements);
        handle = src.handle;

        Debug.Log($"[VoxModel] '{name}' 已放置 '{voxFilePath}'：占地最小角={worldMin}，最大角={worldMax}，" +
                  $"rot={worldRot.eulerAngles}，体素={provider.voxelElements.Count}");
    }
}
