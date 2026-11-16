using System.Collections.Generic;
using UnityEngine;
using VoxReader.Interfaces;

/// <summary>
/// 集中管理 VOX 文件的解析与体素数据的创建与存储。
///
/// 拆成两层：
///   - <see cref="VoxSource"/>：一个 .vox 的**局部坐标**解析结果。同一路径只解析一次，
///     可被任意多次放置复用（解析 + 256 项材质都只占一份）。
///   - 放置：把 source 按「整数平移 + 90° 旋转」写进全局 voxelElements。
///
/// 外部脚本有两种用法：
///   - 低层：<see cref="GetOrParseSource"/> 拿源，自己 <see cref="EmitPlacement"/> 摆放；
///   - 高层：挂一个 <see cref="VoxScene"/>，做到「一个 GameObject = 一个复杂场景」。
/// </summary>
[ExecuteInEditMode]
public class VoxDataProvider : MonoBehaviour
{
    public static VoxDataProvider Instance { get; private set; }

    [Header("Runtime Assets (只读)")]
    [Tooltip("所有已解析的 VOX 资产，按句柄索引存取。外部只读访问请用 GetAsset 等方法")]
    [SerializeField, HideInInspector] private List<VoxAsset> assets = new List<VoxAsset>();

    /// <summary>只读访问资产列表。外部代码不应修改此列表。</summary>
    public IReadOnlyList<VoxAsset> Assets => assets;

    // SVO / DXR 输入：全局扁平数据（所有放置的并集）
    [System.NonSerialized] public List<VoxelElement>    voxelElements    = new List<VoxelElement>();
    [System.NonSerialized] public List<MaterialElement> materialElements = new List<MaterialElement>();

    // 路径 → 解析结果。刻意用实例字段：随 provider 一起销毁，
    // 避免域重载后缓存的 materialBase 指向一个已被重建的空材质表。
    readonly Dictionary<string, VoxSource> sources = new Dictionary<string, VoxSource>();

    void Awake()
    {
        if (Instance != null && Instance != this)
        {
            Destroy(this);
            return;
        }
        Instance = this;
    }

    void OnDestroy()
    {
        UnloadAll();
        if (Instance == this) Instance = null;
    }

    // ============================================================
    //  源层：解析（按路径缓存）
    // ============================================================

    /// <summary>
    /// 解析一个 .vox 并返回**局部坐标**的源。同一路径重复调用直接命中缓存。
    /// 失败返回 null。
    /// </summary>
    public VoxSource GetOrParseSource(string voxFilePath)
    {
        if (string.IsNullOrEmpty(voxFilePath))
        {
            Debug.LogError("[VoxDataProvider] 路径为空");
            return null;
        }

        if (sources.TryGetValue(voxFilePath, out var cached) && cached != null && cached.local != null)
            return cached;

        string absPath = System.IO.Path.Combine(
            System.IO.Directory.GetParent(Application.dataPath).FullName, voxFilePath);

        if (!System.IO.File.Exists(absPath))
        {
            Debug.LogError($"[VoxDataProvider] 文件不存在: {absPath}");
            return null;
        }

        VoxSource src = null;

        // ============================================================
        // 快路径：零拷贝直接解析。
        // parentOffset 传零 → 输出即**局部坐标**；matBase 传零 → materialIndex 落在 0..255。
        // ============================================================
        VoxFastReader.Result fast = null;
        var fastList = new List<VoxelElement>();
        try
        {
            fast = VoxFastReader.Read(absPath, 0, Vector3Int.zero, fastList);
        }
        catch (System.Exception ex)
        {
            Debug.LogWarning($"[VoxDataProvider] 快路径异常，回退 VoxReader：{ex.Message}");
            fast = null;
        }

        if (fast != null)
        {
            src = new VoxSource
            {
                filePath   = voxFilePath,
                local      = fastList.ToArray(),
                mats       = NormalizeMaterials(fast.materials),
                modelCount = fast.modelCount,
            };

            Debug.Log($"[VoxFastReader] '{voxFilePath}'：模型={fast.modelCount}，体素={fast.voxelCount}，" +
                      $"越界={fast.skippedVoxels}，耗时={fast.elapsedMs}ms");
        }
        else
        {
            // ============================================================
            // 回退路径：原 VoxReader（格式不支持 / 结构异常）
            // ============================================================
            var voxFile = VoxReader.VoxReader.Read(absPath);
            if (voxFile == null || voxFile.Models == null || voxFile.Models.Length == 0)
            {
                Debug.LogError($"[VoxDataProvider] 解析失败或无模型: {absPath}");
                return null;
            }

            var mats = ParseMaterialArray(voxFile, out var fwdMap);
            var list = new List<VoxelElement>();
            EmitVoxFile(voxFile, fwdMap, Vector3Int.zero, 0, list);

            src = new VoxSource
            {
                filePath   = voxFilePath,
                local      = list.ToArray(),
                mats       = mats,
                modelCount = voxFile.Models.Length,
            };
        }

        ComputeLocalBounds(src);
        src.materialBase = RegisterMaterials(src.mats);
        src.handle       = RegisterAsset(src);

        if (src.local.Length == 0)
            Debug.LogWarning($"[VoxDataProvider] '{voxFilePath}' 没有产出任何体素（越界或空模型）");

        sources[voxFilePath] = src;

        Debug.Log($"[VoxDataProvider] 已解析源 '{voxFilePath}'，句柄={src.handle}，局部体素={src.local.Length}，" +
                  $"包围盒={src.bounds.min}~(={src.bounds.max})，材质基址={src.materialBase}");
        return src;
    }

    /// <summary>把材质数组补齐到 256 项，避免 materialIndex 越界。</summary>
    static MaterialElement[] NormalizeMaterials(MaterialElement[] mats)
    {
        var arr = new MaterialElement[256];
        if (mats != null)
        {
            int n = Mathf.Min(256, mats.Length);
            for (int i = 0; i < n; i++) arr[i] = mats[i];
        }
        return arr;
    }

    /// <summary>追加 256 项材质到全局表，返回基址。</summary>
    int RegisterMaterials(MaterialElement[] mats)
    {
        int baseIndex = materialElements.Count;
        for (int i = 0; i < mats.Length; i++) materialElements.Add(mats[i]);
        return baseIndex;
    }

    /// <summary>为源分配一个资产槽位（一个源一个槽，重复放置不再占位）。</summary>
    int RegisterAsset(VoxSource src)
    {
        var asset = new VoxAsset { filePath = src.filePath, source = src };
        // 优先复用已卸载的空槽
        for (int i = 0; i < assets.Count; i++)
        {
            if (!assets[i].isActive)
            {
                assets[i] = asset;
                return i;
            }
        }
        assets.Add(asset);
        return assets.Count - 1;
    }

    static void ComputeLocalBounds(VoxSource src)
    {
        if (src.local == null || src.local.Length == 0)
        {
            src.bounds = new BoundsInt(Vector3Int.zero, Vector3Int.one);
            return;
        }

        Vector3Int mn = src.local[0].worldPos;
        Vector3Int mx = mn;
        for (int i = 1; i < src.local.Length; i++)
        {
            var p = src.local[i].worldPos;
            mn = Vector3Int.Min(mn, p);
            mx = Vector3Int.Max(mx, p);
        }
        src.bounds = new BoundsInt(mn, mx - mn + Vector3Int.one);
    }

    // ============================================================
    //  放置层
    // ============================================================

    /// <summary>
    /// 把一个源按「整数平移 + 90° 旋转 + 轴心」写进目标列表。
    /// 调用方不必自己保证对齐：非 90° 倍数的旋转会在这里被吸附（否则体素会挤进同一格产生空洞）。
    /// </summary>
    /// <param name="worldPos">轴心 <paramref name="pivot"/> 要落到的世界整数坐标</param>
    /// <param name="worldRot">可以是任意旋转；非 90° 倍数会被静默吸附到最近的 90° 倍数</param>
    /// <param name="pivot">局部轴心。传 src.bounds.min 时 worldPos 就是「包围盒最小角的世界坐标」；传 zero 时是局部原点的世界坐标</param>
    /// <param name="outVoxels">目标列表，传 null 表示 voxelElements</param>
    public void EmitPlacement(VoxSource src, Vector3Int worldPos, Quaternion worldRot,
                              Vector3Int pivot, List<VoxelElement> outVoxels)
    {
        if (src == null || src.local == null || src.local.Length == 0) return;
        if (outVoxels == null) outVoxels = voxelElements;

        // 底层兜底：低层调用方（程序化生成）可能传任意四元数，这里统一吸附
        worldRot = VoxAlign.SnapRotation(worldRot);

        var local = src.local;
        int need = outVoxels.Count + local.Length;
        if (outVoxels.Capacity < need) outVoxels.Capacity = need;

        int matBase = src.materialBase;

        // 无旋转快路径：纯整数加法，省掉每个体素一次四元数乘法
        if (IsIdentity(worldRot))
        {
            int dx = worldPos.x - pivot.x;
            int dy = worldPos.y - pivot.y;
            int dz = worldPos.z - pivot.z;

            for (int i = 0; i < local.Length; i++)
            {
                var v = local[i];
                outVoxels.Add(new VoxelElement
                {
                    worldPos      = new Vector3Int(v.worldPos.x + dx,
                                                   v.worldPos.y + dy,
                                                   v.worldPos.z + dz),
                    materialIndex = matBase + v.materialIndex,
                });
            }
            return;
        }

        // 旋转路径：90° 倍数下 RoundAxis 是精确的，不会产生缝隙
        for (int i = 0; i < local.Length; i++)
        {
            var v = local[i];
            Vector3 o = worldRot * (Vector3)(v.worldPos - pivot);
            outVoxels.Add(new VoxelElement
            {
                worldPos      = new Vector3Int(worldPos.x + RoundAxis(o.x),
                                               worldPos.y + RoundAxis(o.y),
                                               worldPos.z + RoundAxis(o.z)),
                materialIndex = matBase + v.materialIndex,
            });
        }
    }

    /// <summary>
    /// 兼容旧接口：按路径加载并放到 <paramref name="parent"/> 的位置。
    /// 同一路径只解析一次。旧行为是「只加平移、不加轴心、不旋转」，这里保持不变。
    /// </summary>
    public int Load(string voxFilePath, Transform parent = null)
    {
        var src = GetOrParseSource(voxFilePath);
        if (src == null) return -1;

        Vector3Int offset = parent != null ? RoundToInt(parent.position) : Vector3Int.zero;
        EmitPlacement(src, offset, Quaternion.identity, Vector3Int.zero, voxelElements);

        Debug.Log($"[VoxDataProvider] 已放置 '{voxFilePath}'，句柄={src.handle}，" +
                  $"体素={voxelElements.Count}，材质={materialElements.Count}");
        return src.handle;
    }

    /// <summary>清空场景体素，但保留已解析的源缓存与材质表（供重新 Bake 复用）。</summary>
    public void ClearVoxels()
    {
        voxelElements.Clear();
    }

    /// <summary>按句柄获取资产数据，句柄无效或已卸载返回 null。</summary>
    public VoxAsset GetAsset(int handle)
    {
        if (handle < 0 || handle >= assets.Count) return null;
        var a = assets[handle];
        if (!a.isActive) return null;
        return a;
    }

    public IVoxFile GetVoxFile(int handle) => GetAsset(handle)?.voxFile;
    public IList<VoxelElement> GetVoxelElements(int handle) => voxelElements;
    public IList<MaterialElement> GetMaterialElements(int handle) => materialElements;

    /// <summary>已注册资产槽位总数（含已卸载的空槽）。</summary>
    public int Count => assets.Count;

    /// <summary>卸载指定句柄的资产（释放槽位）。
    /// 不将槽位置 null（Unity 序列化不支持 List null 元素），仅标记 isActive=false。</summary>
    public void Unload(int handle)
    {
        if (handle < 0 || handle >= assets.Count) return;
        var a = assets[handle];
        if (!a.isActive) return;
        a.Dispose();
        Debug.Log($"[VoxDataProvider] 已卸载句柄={handle}");
    }

    /// <summary>卸载全部资产。</summary>
    public void UnloadAll()
    {
        for (int i = 0; i < assets.Count; i++)
        {
            if (assets[i] != null && assets[i].isActive)
                assets[i].Dispose();
        }
        sources.Clear();
        voxelElements.Clear();
        materialElements.Clear();
    }

    // ============================================================
    //  内部：回退路径的材质解析（自解析 MATL chunk 原始字节）
    // ============================================================

    /// <summary>解析 256 项材质（palette 默认 + MATL 覆盖），并返回 remapped→raw 映射。</summary>
    static MaterialElement[] ParseMaterialArray(IVoxFile voxFile, out int[] colorIndexFwdMap)
    {
        var arr = new MaterialElement[256];

        // 构建 forward map: remapped ColorIndex → raw palette index（从 IMAP chunk）
        colorIndexFwdMap = new int[256];
        for (int i = 0; i < 256; i++) colorIndexFwdMap[i] = i; // 默认无映射
        if (voxFile.Chunks != null)
        {
            foreach (var chunk in voxFile.Chunks)
            {
                if (chunk != null && chunk.Type == VoxReader.ChunkType.IndexMap && chunk.Content != null && chunk.Content.Length >= 256)
                {
                    // IMAP[display_pos] = raw_palette_index (1-based)
                    for (int i = 0; i < 256; i++)
                        colorIndexFwdMap[i] = chunk.Content[i] - 1; // → 0-based raw index
                    break;
                }
            }
        }

        // Phase A: 用 RAW palette 为 256 槽填默认 Diffuse
        // 统一使用 raw 空间：RawColors[k] 对应 raw palette index k（0-based，k=0 为空）
        // 这样与 MATL id（raw 空间）和体素 raw color index 对齐
        for (int i = 0; i < 256; i++)
        {
            var me = new MaterialElement { type = 0f }; // 0=Diffuse
            if (voxFile.Palette != null && voxFile.Palette.RawColors != null && i < voxFile.Palette.RawColors.Length)
            {
                var c = voxFile.Palette.RawColors[i];
                me.color = new Color(
                    Mathf.GammaToLinearSpace(c.R / 255f),
                    Mathf.GammaToLinearSpace(c.G / 255f),
                    Mathf.GammaToLinearSpace(c.B / 255f),
                    c.A / 255f);
            }
            arr[i] = me;
        }

        // Phase B: 遍历递归找 MaterialNew chunk，自解析覆盖
        ParseMaterialChunksInto(voxFile.Chunks, arr);
        return arr;
    }

    static void ParseMaterialChunksInto(IChunk[] chunks, MaterialElement[] arr)
    {
        if (chunks == null) return;
        foreach (var chunk in chunks)
        {
            if (chunk == null) continue;
            if (chunk.Type == VoxReader.ChunkType.MaterialNew && chunk.Content != null && chunk.Content.Length >= 4)
            {
                ParseOneMaterialInto(chunk.Content, arr);
            }
            if (chunk.Children != null && chunk.Children.Length > 0)
                ParseMaterialChunksInto(chunk.Children, arr);
        }
    }

    /// <summary>解析单个 MATL chunk 的 Content 字节：int32 id + DICT{string,string}。</summary>
    static void ParseOneMaterialInto(byte[] content, MaterialElement[] arr)
    {
        int offset = 0;
        int id = System.BitConverter.ToInt32(content, offset); offset += 4;
        // MATL id 是 raw palette index（1-based），转为 0-based slot
        int slot = id - 1;
        if (slot < 0 || slot >= arr.Length) return;

        int pairCount = System.BitConverter.ToInt32(content, offset); offset += 4;
        var me = arr[slot];

        for (int p = 0; p < pairCount && offset < content.Length; p++)
        {
            if (offset + 4 > content.Length) break;
            int keyLen = System.BitConverter.ToInt32(content, offset); offset += 4;
            if (offset + keyLen > content.Length) break;
            string key = System.Text.Encoding.ASCII.GetString(content, offset, keyLen); offset += keyLen;

            if (offset + 4 > content.Length) break;
            int valLen = System.BitConverter.ToInt32(content, offset); offset += 4;
            if (offset + valLen > content.Length) break;
            string val = System.Text.Encoding.ASCII.GetString(content, offset, valLen); offset += valLen;

            // 按 key 覆盖 MaterialElement 字段；未知 key 静默忽略（前向兼容）
            switch (key)
            {
                case "_type":
                    // MagicaVoxel 存的是字符串（"_emit"/"_metal"/"_glass"/"_diffuse"），不是数字
                    switch (val)
                    {
                        case "_emit":   me.type = 3f; break;   // Emissive
                        case "_metal":  me.type = 1f; break;   // Metal
                        case "_glass":  me.type = 2f; break;   // Glass
                        case "_diffuse": me.type = 0f; break;  // Diffuse
                        case "_cloud":  me.type = 4f; break;   // Cloud
                        case "_blend":  me.type = 5f; break;   // Blend
                        default:
                            float mt; if (float.TryParse(val, System.Globalization.NumberStyles.Float, System.Globalization.CultureInfo.InvariantCulture, out mt)) me.type = mt;
                            break;
                    }
                    break;
                case "_emit":
                    // MagicaVoxel 用 _emit=1 标记发光（配合 _type="_emit"）
                    if (val == "1") me.type = 3f; // Emissive
                    break;
                case "_weight": float w; if (float.TryParse(val, System.Globalization.NumberStyles.Float, System.Globalization.CultureInfo.InvariantCulture, out w)) me.weight = w; break;
                case "_rough":  float r; if (float.TryParse(val, System.Globalization.NumberStyles.Float, System.Globalization.CultureInfo.InvariantCulture, out r)) me.rough  = r; break;
                case "_spec":   float s; if (float.TryParse(val, System.Globalization.NumberStyles.Float, System.Globalization.CultureInfo.InvariantCulture, out s)) me.spec   = s; break;
                case "_ior":    float io; if (float.TryParse(val, System.Globalization.NumberStyles.Float, System.Globalization.CultureInfo.InvariantCulture, out io)) me.ior = io; break;
                case "_att":    float at; if (float.TryParse(val, System.Globalization.NumberStyles.Float, System.Globalization.CultureInfo.InvariantCulture, out at)) me.att = at; break;
                case "_flux":   float fl; if (float.TryParse(val, System.Globalization.NumberStyles.Float, System.Globalization.CultureInfo.InvariantCulture, out fl)) me.flux = fl; break;
                // 未知 key 静默忽略
            }
        }
        arr[slot] = me;
    }

    // ============================================================
    //  内部：把 VoxReader 的模型集按局部坐标写进目标列表
    // ============================================================

    /// <summary>
    /// 回退路径的体素展开。parentOffset 传零即**局部坐标**，matOffset 传零即 0..255 局部材质。
    /// </summary>
    static void EmitVoxFile(IVoxFile voxFile, int[] colorIndexFwdMap, Vector3Int parentOffset,
                           int matOffset, List<VoxelElement> outVoxels)
    {
        for (int i = 0; i < voxFile.Models.Length; i++)
        {
            var model = voxFile.Models[i];

            int sx = Mathf.Max(1, (int)model.LocalSize.X);
            int sy = Mathf.Max(1, (int)model.LocalSize.Y);
            int sz = Mathf.Max(1, (int)model.LocalSize.Z);

            // chunk 在 VOX 文件内的全局偏移（Vox→Unity: Y↔Z 交换，四舍五入到整数）
            Vector3Int chunkOffset = new Vector3Int(
                Mathf.RoundToInt(model.GlobalPosition.X),
                Mathf.RoundToInt(model.GlobalPosition.Z),
                Mathf.RoundToInt(model.GlobalPosition.Y));

            // chunk 旋转（Vox→Unity 坐标系转换）
            Quaternion rot = Matrix3ToQuaternion(model.GlobalRotation);

            // chunk 中心在局部空间的位置（含 YZ 交换）
            Vector3 chunkCenterLocal = new Vector3(sx * 0.5f, sz * 0.5f, sy * 0.5f);

            foreach (var voxel in model.Voxels)
            {
                int ix = (int)voxel.LocalPosition.X;
                int iy = (int)voxel.LocalPosition.Y;
                int iz = (int)voxel.LocalPosition.Z;
                if (ix < 0 || ix >= sx || iy < 0 || iy >= sy || iz < 0 || iz >= sz)
                    continue;

                // 体素相对于 chunk 中心的局部偏移（含 YZ 交换）
                Vector3 localOffset = new Vector3(ix, iz, iy) - chunkCenterLocal;
                // 绕模型自身中心旋转，但模型的最小角落在 chunkOffset 上：
                // _t 是最小角而不是中心，减掉再补回来（无旋转时两者完全抵消）
                Vector3 worldOffset = rot * localOffset + chunkCenterLocal;
                Vector3Int pos = parentOffset + chunkOffset + RoundToInt(worldOffset);

                int rawColorIndex = colorIndexFwdMap[voxel.ColorIndex]; // remapped → raw
                outVoxels.Add(new VoxelElement
                {
                    worldPos      = pos,
                    materialIndex = matOffset + rawColorIndex
                });
            }
        }
    }

    /// <summary>
    /// 四舍五入到最近的整数（round half up），避免 Unity RoundToInt 的银行家舍入问题。
    /// </summary>
    static Vector3Int RoundToInt(Vector3 v)
    {
        return new Vector3Int(
            Mathf.FloorToInt(v.x + 0.5f),
            Mathf.FloorToInt(v.y + 0.5f),
            Mathf.FloorToInt(v.z + 0.5f));
    }

    /// <summary>单轴四舍五入（round half up）。90° 旋转下结果是精确整数。</summary>
    public static int RoundAxis(float v) => Mathf.FloorToInt(v + 0.5f);

    static bool IsIdentity(Quaternion q)
    {
        float ax = Mathf.Abs(q.x), ay = Mathf.Abs(q.y), az = Mathf.Abs(q.z), aw = Mathf.Abs(q.w);
        return ax < 1e-4f && ay < 1e-4f && az < 1e-4f && aw > 1f - 1e-4f;
    }

    /// <summary>将 VoxReader.Matrix3（Vox 坐标系）转换为 Unity Quaternion。
    /// 自动完成 Vox→Unity 的 Y/Z 轴交换。</summary>
    static Quaternion Matrix3ToQuaternion(VoxReader.Matrix3 m)
    {
        float m00 = m[0, 0], m01 = m[0, 1], m02 = m[0, 2];
        float m10 = m[1, 0], m11 = m[1, 1], m12 = m[1, 2];
        float m20 = m[2, 0], m21 = m[2, 1], m22 = m[2, 2];

        // Vox→Unity: X→X, Y→Z, Z→Y
        // R_unity = SwapYZ * R_vox * SwapYZ
        float u00 = m00,  u01 = m02,  u02 = m01;
        float u10 = m20,  u11 = m22,  u12 = m21;
        float u20 = m10,  u21 = m12,  u22 = m11;

        Matrix4x4 mat = new Matrix4x4();
        mat[0,0] = u00; mat[0,1] = u01; mat[0,2] = u02;
        mat[1,0] = u10; mat[1,1] = u11; mat[1,2] = u12;
        mat[2,0] = u20; mat[2,1] = u21; mat[2,2] = u22;
        mat[3,3] = 1f;

        return mat.rotation;
    }
}

/// <summary>
/// 一个 .vox 的解析结果，坐标已归一到**局部空间**（.vox 内部场景图 nTRN/nGRP/nSHP 的位置与旋转
/// 已在解析时烘进 local）。同一路径只解析一次，可被任意多次放置复用。
/// </summary>
public class VoxSource
{
    public string filePath;

    /// <summary>局部分体素：worldPos = 局部最小角，materialIndex = 局部材质索引 0..255。</summary>
    public VoxelElement[] local;

    /// <summary>本资产的 256 项材质（未加 materialBase）。</summary>
    public MaterialElement[] mats;

    /// <summary>局部包围盒，体素占据 [bounds.min, bounds.max)。</summary>
    public BoundsInt bounds;

    /// <summary>本资产材质在全局 materialElements 中的起始索引。</summary>
    public int materialBase;

    /// <summary>VoxDataProvider.Assets 中的槽位。</summary>
    public int handle = -1;

    public int modelCount;
}

/// <summary>
/// 一个已加载的 VOX 资产：对应一个 <see cref="VoxSource"/>。
/// 由 VoxDataProvider 创建并管理生命周期。
/// </summary>
[System.Serializable]
public class VoxAsset
{
    public string filePath;
    [System.NonSerialized] public IVoxFile voxFile;
    [System.NonSerialized] public VoxSource source;

    /// <summary>标记资产是否有效。Dispose 后置为 false，参与序列化以跨重编译保持。</summary>
    public bool isActive = true;

    /// <summary>标记资产为无效。</summary>
    public void Dispose()
    {
        isActive = false;
    }
}
