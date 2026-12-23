using System.Collections.Generic;
using UnityEngine;

/// <summary>一条放置项（Inspector 里可增删排序的列表元素）。</summary>
[System.Serializable]
public struct VoxPlacement
{
    [Tooltip("相对工程根目录的 .vox 路径")]
    public string path;

    [Tooltip("放置后占地的 AABB 最小角（整数格）；旋转 90° 后仍是占地最小角，不是轴心落点")]
    public Vector3Int localPosition;

    [Tooltip("相对根节点的旋转；非 90° 倍数会被强制吸附")]
    public Vector3Int localEuler90;
}

/// <summary>
/// 一个 GameObject = 一个复杂 VOX 场景。
///
/// 挂在本物体上，把多条 <see cref="VoxPlacement"/> 或用多个 <see cref="VoxModel"/> 组件
/// （本物体或子物体上都行）声明放置，统一在 <see cref="Bake"/> 里合成到全局体素数据。
///
/// 最终世界变换：
///   worldRot   = 根旋转 · Euler90(localEuler90)
///   worldVoxel = 锚点 + worldRot · (局部体素 − 轴心)
///
/// localPosition 描述「这块在根节点局部空间里占的 AABB 最小角」，随根节点整体刚性旋转；
/// 旋转 90° 后它依然是那块的最小角，与源包围盒最小角落在哪无关。
///
/// 轴心取源包围盒最小角（bounds.min，整数），代码里先把轴心回退到「旋转后落在最小角的那个角」
/// 再按点旋转，所以根节点转到任意 90° 倍数，整城都只是整体转过去，不会逐块错开。
///
/// 同一路径只解析一次（<see cref="VoxDataProvider.GetOrParseSource"/>），
/// 摆 N 份只是 N 次坐标展开，不会重复解析与重复占材质表。
/// </summary>
[DisallowMultipleComponent]
[ExecuteInEditMode]
public class VoxScene : MonoBehaviour
{
    [Header("放置列表")]
    [Tooltip("本列表 + 本物体及子物体上的 VoxModel 组件，共同决定这个场景")]
    public List<VoxPlacement> placements = new List<VoxPlacement>();

    [Header("渲染")]
    [Tooltip("体素世界缩放（全局唯一缩放，per-instance 缩放会被忽略）")]
    public float voxelScale = 1f;

    [Header("生命周期")]
    public bool bakeOnStart = true;

    /// <summary>当前生效的 VoxScene（相机侧据此取 voxelScale）。</summary>
    public static VoxScene Active { get; private set; }

    /// <summary>每次 Bake 自增；CameraRender 据此判断是否需要重建光追场景。</summary>
    public static int BakedVersion { get; private set; }

    void Awake()
    {
        if (Active == null || !Active.isActiveAndEnabled) Active = this;
    }

    void Start()
    {
        // 编辑模式下不自动 Bake：解析大 VOX 要几百毫秒到秒级，打开场景就卡不合适。
        // 编辑期要预览请用右键菜单「Bake」。
        if (bakeOnStart && Application.isPlaying) Bake();
    }

    /// <summary>
    /// 找一个 VoxModel 应当归属的 VoxScene：只看自身与祖先。
    /// 必须和 <see cref="Bake"/> 的收集范围（GetComponentsInChildren）严格一致，
    /// 否则会出现「归属给了一个收不到自己的场景，结果既不进 Bake 也不独立加载」的静默消失。
    /// 返回 null 表示没有场景驱动，该 VoxModel 走旧的独立加载路径。
    /// </summary>
    public static VoxScene FindDriverFor(VoxModel model)
    {
        if (model == null) return null;

        for (Transform t = model.transform; t != null; t = t.parent)
        {
            var s = t.GetComponent<VoxScene>();
            // 祖先里有 VoxScene 就一定归它管，绝不退回独立加载（否则同一条声明会被放两次）
            if (s != null && s.isActiveAndEnabled) return s;
        }

        return null;
    }

    /// <summary>
    /// 收集全部放置项 → 清空旧体素 → 逐条展开 → 递增 <see cref="BakedVersion"/>。
    /// 已解析的源与材质表会保留，重复 Bake 不会重新解析文件。
    /// </summary>
    [ContextMenu("Bake")]
    public void Bake()
    {
        var provider = VoxDataProvider.Instance;
        if (provider == null) provider = FindObjectOfType<VoxDataProvider>();
        if (provider == null)
        {
            Debug.LogError("[VoxScene] 场景中未找到 VoxDataProvider，请先挂载该组件。");
            return;
        }

        // 谁 Bake 谁决定 voxelScale（多 VoxScene 时以最后一次为准）
        Active = this;

        string label = "[VoxScene] " + name;

        // 1. 根节点强制对齐：位置取整、旋转吸附 90°、缩放必须为 1
        Vector3Int rootPos = VoxAlign.ToIntegerPosition(transform.position, label);
        Quaternion rootRot = VoxAlign.ToSnappedRotation(transform.rotation, label);
        VoxAlign.ValidateScale(transform.lossyScale, label);

        // 2. 收集放置项（列表 + VoxModel 组件）
        var entries = new List<VoxPlacement>();
        for (int i = 0; i < placements.Count; i++)
        {
            if (!string.IsNullOrEmpty(placements[i].path)) entries.Add(placements[i]);
        }

        var models = GetComponentsInChildren<VoxModel>(true);
        for (int i = 0; i < models.Length; i++)
        {
            var m = models[i];
            if (m == null || !m.active || !m.isActiveAndEnabled) continue;
            if (string.IsNullOrEmpty(m.voxFilePath)) continue;
            entries.Add(new VoxPlacement
            {
                path         = m.voxFilePath,
                localPosition = m.localPosition,
                localEuler90  = m.localEuler90,
            });
        }

        if (entries.Count == 0)
        {
            Debug.LogWarning("[VoxScene] 没有任何放置项，跳过 Bake");
            return;
        }

        // 3. 清空旧体素（源缓存与材质表保留，不重复解析）
        provider.ClearVoxels();

        // 4. 逐条展开
        int placed = 0, failed = 0;
        for (int i = 0; i < entries.Count; i++)
        {
            var e = entries[i];
            var src = provider.GetOrParseSource(e.path);
            if (src == null)
            {
                failed++;
                Debug.LogError($"{label} 放置[{i}] '{e.path}' 解析失败，已跳过");
                continue;
            }

            string itemLabel = label + " 放置[" + i + "] '" + e.path + "'";
            Quaternion entryRot = VoxAlign.Euler90ToRotation(e.localEuler90, itemLabel);
            Quaternion worldRot = rootRot * entryRot;
            // localPosition 描述的是「在根节点局部空间里占的那块 AABB 最小角」，
            // 它随根节点一起做刚体旋转。但 AABB 最小角本身是个盒子角，不能当点直接旋转：
            // 盒子转 90° 后最小角会换到另一个角，差额正好是该轴上的尺寸。
            // 所以先把轴心回退到「旋转后落在最小角的那个角」，再按点旋转：
            //     pivotRoot = localPosition − RotatedMinOffset(entryRot, size)
            //     anchor    = rootPos + rootRot · pivotRoot
            // 这样最终的占用就是 rootPos + rootRot ·（根局部空间里的占用），天然刚体。
            Vector3Int pivotLocal = src.bounds.min;
            Vector3Int pivotRoot = e.localPosition - VoxAlign.RotatedMinOffset(entryRot, src.bounds.size);
            Vector3Int anchor = rootPos + VoxAlign.Round(rootRot * (Vector3)pivotRoot);

            provider.EmitPlacement(src, anchor, worldRot, pivotLocal, provider.voxelElements);
            placed++;
        }

        BakedVersion++;

        // 打印合并后的场景包围盒（活跃体素 AABB，端点均含）
        LogSceneBounds(label, provider.voxelElements);

        Debug.Log($"[VoxScene] '{name}' Bake 完成：放置={placed}" + (failed > 0 ? $"（失败 {failed}）" : "") +
                  $"，体素={provider.voxelElements.Count}，材质={provider.materialElements.Count}，" +
                  $"版本={BakedVersion}");
    }

    /// <summary>统计并打印活跃体素（跳过 materialIndex &lt; 0 墓碑）的包围盒最小/最大角，端点均含。</summary>
    static void LogSceneBounds(string label, List<VoxelElement> voxels)
    {
        bool any = false;
        int mnx = 0, mny = 0, mnz = 0, mxx = 0, mxy = 0, mxz = 0;
        for (int i = 0; i < voxels.Count; i++)
        {
            var v = voxels[i];
            if (v.materialIndex < 0) continue;
            Vector3Int c = v.worldPos;
            if (!any)
            {
                mnx = mxx = c.x; mny = mxy = c.y; mnz = mxz = c.z;
                any = true;
            }
            else
            {
                if (c.x < mnx) mnx = c.x; if (c.x > mxx) mxx = c.x;
                if (c.y < mny) mny = c.y; if (c.y > mxy) mxy = c.y;
                if (c.z < mnz) mnz = c.z; if (c.z > mxz) mxz = c.z;
            }
        }

        if (!any)
        {
            Debug.LogWarning($"{label} 场景包围盒：无活跃体素");
            return;
        }

        Debug.Log($"{label} 场景包围盒：最小角=({mnx},{mny},{mnz})，最大角=({mxx},{mxy},{mxz})，" +
                  $"尺寸=({mxx - mnx + 1},{mxy - mny + 1},{mxz - mnz + 1})");
    }

    /// <summary>
    /// 把根节点的 Transform 写回对齐后的值。Bake 只强制体素坐标，不会改场景数据；
    /// 想让 Gizmo 和体素重合时手动点这个。
    /// </summary>
    [ContextMenu("对齐自身 Transform")]
    public void SnapOwnTransform()
    {
        Vector3Int p = VoxAlign.ToIntegerPosition(transform.position);
        Quaternion r = VoxAlign.ToSnappedRotation(transform.rotation);
        transform.SetPositionAndRotation((Vector3)p, r);
        Debug.Log($"[VoxScene] '{name}' Transform 已对齐：pos={(Vector3)p}，rot={r.eulerAngles}");
    }
}

/// <summary>
/// 体素世界的强制对齐工具。
///
/// 体素砖以整数格为单位（<c>gx &gt;&gt; 3</c> 定位砖、<c>RoundToInt</c> 落格），所以：
///   - 平移必须整数，否则整块错半格、砖算到邻居；
///   - 旋转必须是 90° 倍数，否则两个体素会被挤进同一格，产生空洞 + 重叠；
///   - 缩放只能是 1（全局 voxelScale 是唯一缩放），否则整数格漂移。
/// 违反时这里统一纠正并告警，调用方不必各自保证。
/// </summary>
public static class VoxAlign
{
    /// <summary>四舍五入到最近整数（round half up，负数也正确）。</summary>
    public static Vector3Int Round(Vector3 v) => new Vector3Int(
        Mathf.FloorToInt(v.x + 0.5f),
        Mathf.FloorToInt(v.y + 0.5f),
        Mathf.FloorToInt(v.z + 0.5f));

    /// <summary>位置强制取整。不是整数时告警。</summary>
    public static Vector3Int ToIntegerPosition(Vector3 p, string label = null)
    {
        Vector3Int i = Round(p);
        if (label != null && (Vector3)i != p)
            Debug.LogWarning($"{label}: 位置 {p} 不是整数，已强制对齐到 {i}（体素砖需要整数格）");
        return i;
    }

    /// <summary>四元数强制吸附到最近的 90° 倍数（静默，不告警）。底层兜底用。</summary>
    public static Quaternion SnapRotation(Quaternion q)
    {
        Vector3 e = q.eulerAngles;
        return Quaternion.Euler(SnapAxis(e.x), SnapAxis(e.y), SnapAxis(e.z));
    }

    /// <summary>
    /// 旋转 90° 后，体素体（局部占据 [0, size-1]）相对锚点的 AABB 最小偏移。
    /// 用来把「放置后占地的最小角」换算成 <see cref="VoxDataProvider.EmitPlacement"/> 需要的轴心锚点。
    /// ⚠ 必须用 size-1（体素格点）而不是 size（连续包围盒）：用 size 时旋转轴为负向的轴会多偏 1 格，
    ///   导致旋转放置的部件与相邻部件错开 1 个体素（如 City-1 的 sidewalk_quarter 旋转件）。
    /// </summary>
    public static Vector3Int RotatedMinOffset(Quaternion q, Vector3Int size)
    {
        Vector3Int hi = size - Vector3Int.one;
        Vector3Int mn = new Vector3Int(int.MaxValue, int.MaxValue, int.MaxValue);
        for (int c = 0; c < 8; c++)
        {
            var p = new Vector3((c & 1) != 0 ? hi.x : 0,
                                (c & 2) != 0 ? hi.y : 0,
                                (c & 4) != 0 ? hi.z : 0);
            mn = Vector3Int.Min(mn, Round(q * p));
        }
        return mn;
    }

    /// <summary>
    /// 旋转 90° 后，体素体（局部占据 [0, size-1]）相对锚点的 AABB 最小/最大偏移（均含端点）。
    /// 与 <see cref="RotatedMinOffset"/> 同语义，额外给出最大角，用于日志核对真实占地。
    /// </summary>
    public static void RotatedVoxelBounds(Quaternion q, Vector3Int size, out Vector3Int min, out Vector3Int max)
    {
        Vector3Int hi = size - Vector3Int.one;
        min = new Vector3Int(int.MaxValue, int.MaxValue, int.MaxValue);
        max = new Vector3Int(int.MinValue, int.MinValue, int.MinValue);
        for (int c = 0; c < 8; c++)
        {
            var p = new Vector3((c & 1) != 0 ? hi.x : 0,
                                (c & 2) != 0 ? hi.y : 0,
                                (c & 4) != 0 ? hi.z : 0);
            Vector3Int r = Round(q * p);
            min = Vector3Int.Min(min, r);
            max = Vector3Int.Max(max, r);
        }
    }

    /// <summary>四元数强制吸附到最近的 90° 倍数。</summary>
    public static Quaternion ToSnappedRotation(Quaternion q, string label = null)
    {
        Vector3 e = q.eulerAngles;
        Vector3Int s = new Vector3Int(SnapAxis(e.x), SnapAxis(e.y), SnapAxis(e.z));

        if (label != null && !IsSameEuler(e, s))
            Debug.LogWarning($"{label}: 旋转 {e} 不是 90° 倍数，已强制吸附到 {s}");

        return Quaternion.Euler(s.x, s.y, s.z);
    }

    /// <summary>欧拉角强制吸附到 90° 倍数（每轴独立）。</summary>
    public static Vector3Int SnapEuler90(Vector3Int e, string label = null)
    {
        Vector3Int s = new Vector3Int(SnapAxis(e.x), SnapAxis(e.y), SnapAxis(e.z));
        if (label != null && s != e)
            Debug.LogWarning($"{label}: 欧拉角 {e} 不是 90° 倍数，已强制吸附到 {s}");
        return s;
    }

    /// <summary>欧拉角（自动吸附）→ 四元数。</summary>
    public static Quaternion Euler90ToRotation(Vector3Int e, string label = null)
    {
        var s = SnapEuler90(e, label);
        return Quaternion.Euler(s.x, s.y, s.z);
    }

    /// <summary>缩放必须为 1；不为 1 时告警（体素世界不支持 per-instance 缩放）。</summary>
    public static void ValidateScale(Vector3 scale, string label = null)
    {
        if (Mathf.Abs(scale.x - 1f) > 1e-3f ||
            Mathf.Abs(scale.y - 1f) > 1e-3f ||
            Mathf.Abs(scale.z - 1f) > 1e-3f)
        {
            Debug.LogWarning($"{label}: 缩放 {scale} 会被忽略（体素世界只有全局 voxelScale；" +
                             $"非 1 缩放会让整数格漂移产生空洞）");
        }
    }

    static int SnapAxis(float deg)
    {
        int n = Mathf.RoundToInt(deg / 90f) * 90;
        return ((n % 360) + 360) % 360;
    }

    static bool IsSameEuler(Vector3 a, Vector3Int b) =>
        Mathf.Abs(Mathf.DeltaAngle(a.x, b.x)) < 0.01f &&
        Mathf.Abs(Mathf.DeltaAngle(a.y, b.y)) < 0.01f &&
        Mathf.Abs(Mathf.DeltaAngle(a.z, b.z)) < 0.01f;
}
