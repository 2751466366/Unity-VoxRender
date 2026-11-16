using System.Collections.Generic;
using System.IO;
using UnityEditor;
using UnityEditor.SceneManagement;
using UnityEngine;

/// <summary>
/// 按 <c>Assets/Scenes/Vox/City/placements.json</c> 在选定对象下搭出与 <c>city_all.vox</c> 相同的场景：
/// 一个根物体（挂 <see cref="VoxScene"/>）+ N 个 <see cref="VoxModel"/> 子物体，由 VoxScene 统一 Bake。
///
/// 坐标换算（见 City/README.md 第 2 节）：
///   - placements.json 的 vox_min_fine 是 **VOX 空间**（X 东 / Y 北 / Z 上）的占地最小角；
///   - 本工程的 loader 用 (x, z, y) 的镜像映射，所以引擎坐标 = (vox_min.x, vox_min.z, vox_min.y)，
///     这是纯轴置换（不取反），最小角仍是最小角；
///   - 镜像会翻转手性，绕 Z 轴的旋转角在引擎里要取负（README 已注明）。
/// </summary>
public static class VoxCityBuilder
{
    const string JsonAssetPath = "Assets/Scenes/Vox/City/placements.json";
    const string VoxDir        = "Assets/Scenes/Vox/City";
    const string RootName      = "city";

    [System.Serializable]
    class JsonRoot { public Placement[] placements; }

    [System.Serializable]
    class Placement
    {
        public int     index;
        public string  part;
        public float[] vox_min_fine;   // VOX 空间占地最小角
        public float[] size_fine;      // 已旋转后的体素尺寸
        public int     rotation_y_deg;
    }

    [MenuItem("Tools/VoxRender/搭建 City 场景 (placements.json)")]
    static void BuildCity()
    {
        string jsonPath = Path.Combine(Directory.GetParent(Application.dataPath).FullName, JsonAssetPath);
        if (!File.Exists(jsonPath))
        {
            Debug.LogError($"[VoxCityBuilder] 找不到 {jsonPath}");
            return;
        }

        var root = JsonUtility.FromJson<JsonRoot>(File.ReadAllText(jsonPath));
        if (root == null || root.placements == null || root.placements.Length == 0)
        {
            Debug.LogError("[VoxCityBuilder] placements.json 解析失败或没有放置项");
            return;
        }

        Undo.IncrementCurrentGroup();
        int undoGroup = Undo.GetCurrentGroup();
        Undo.SetCurrentGroupName("Build City from placements.json");

        // ---- 1. 找/建根物体 ----
        GameObject host = ResolveHost();

        // ---- 2. 根上挂 VoxScene ----
        var scene = host.GetComponent<VoxScene>();
        if (scene == null) scene = Undo.AddComponent<VoxScene>(host);
        Undo.RecordObject(scene, "VoxScene");
        scene.bakeOnStart               = true;
        scene.voxelScale                = ResolveFaceScale();
        scene.placements.Clear();       // 本工具走「子物体组件」路线，避免列表与组件重复放置

        // ---- 3. 清掉上一次生成的子物体 ----
        var oldChildren = new List<GameObject>();
        for (int i = 0; i < host.transform.childCount; i++)
        {
            var c = host.transform.GetChild(i);
            if (c.GetComponent<VoxModel>() != null) oldChildren.Add(c.gameObject);
        }
        foreach (var go in oldChildren) Undo.DestroyObjectImmediate(go);

        // ---- 4. 逐条生成 VoxModel 子物体 ----
        var engineMin = new Vector3Int(int.MaxValue, int.MaxValue, int.MaxValue);
        var engineMax = new Vector3Int(int.MinValue, int.MinValue, int.MinValue);
        int created = 0;

        foreach (var p in root.placements)
        {
            if (p == null || string.IsNullOrEmpty(p.part) || p.vox_min_fine == null || p.vox_min_fine.Length < 3)
                continue;

            // VOX 空间 → 引擎空间：最小角做 (x, z, y) 置换，再乘 16（1 体素 = 0.0625）
            var minVox = new Vector3Int(
                Mathf.RoundToInt(p.vox_min_fine[0]),
                Mathf.RoundToInt(p.vox_min_fine[2]),
                Mathf.RoundToInt(p.vox_min_fine[1]));

            var sizeVox = new Vector3Int(0, 0, 0);
            if (p.size_fine != null && p.size_fine.Length >= 3)
                sizeVox = new Vector3Int(
                    Mathf.RoundToInt(p.size_fine[0]),
                    Mathf.RoundToInt(p.size_fine[2]),
                    Mathf.RoundToInt(p.size_fine[1]));

            engineMin = Vector3Int.Min(engineMin, minVox);
            engineMax = Vector3Int.Max(engineMax, minVox + sizeVox);

            var go = new GameObject($"{p.index:00}_{p.part}");
            Undo.RegisterCreatedObjectUndo(go, "Place " + p.part);
            go.transform.SetParent(host.transform, false);

            var model = Undo.AddComponent<VoxModel>(go);
            model.voxFilePath  = $"{VoxDir}/{p.part}.vox";
            model.localPosition = minVox;
            // 镜像映射下绕 Y 的旋转取负
            model.localEuler90 = new Vector3Int(0, Normalize(-p.rotation_y_deg), 0);
            model.active       = true;
            model.loadOnStart  = false;   // 由 VoxScene 统一 Bake
            model.voxelScale   = scene.voxelScale;
            created++;
        }

        // ---- 5. 关掉会与 VoxScene 抢提交的独立 VoxModel ----
        var conflicts = new List<string>();
        foreach (var m in Object.FindObjectsOfType<VoxModel>())
        {
            if (m.transform.IsChildOf(host.transform)) continue;
            if (!m.loadOnStart && !m.isActiveAndEnabled) continue;
            Undo.RecordObject(m, "Disable Standalone VoxModel");
            m.loadOnStart = false;
            EditorUtility.SetDirty(m);
            conflicts.Add(m.name);
        }

        Undo.CollapseUndoOperations(undoGroup);
        EditorSceneManager.MarkSceneDirty(host.scene);

        var bbox = engineMax - engineMin;
        Debug.Log($"[VoxCityBuilder] 已在 '{host.name}' 下生成 {created} 个 VoxModel，" +
                  $"体素世界缩放={scene.voxelScale}。\n" +
                  $"预期引擎体积范围：min={engineMin}，max={engineMax}，尺寸={bbox}" +
                  $"（≈ {bbox.x * 0.0625f:0.##} × {bbox.z * 0.0625f:0.##} × {bbox.y * 0.0625f:0.##} m）。\n" +
                  $"坐标系原点在路口中心（与 placements.json 一致）。若 city_all.vox 的块坐标从 0 起，" +
                  $"把 '{host.name}' 的 position 设成 {-engineMin} 就能两套完全重合。\n" +
                  (conflicts.Count > 0
                      ? $"已关闭这些会抢提交的独立 VoxModel：{string.Join("、", conflicts)}（可用 Ctrl+Z 撤销）"
                      : "没有发现会抢提交的独立 VoxModel。") +
                  "\n选中 '" + host.name + "' 右键 VoxScene → Bake，或直接进入 Play 模式。");
    }

    /// <summary>优先用当前选中的空物体，其次找场景里名为 city 的物体，最后新建。</summary>
    static GameObject ResolveHost()
    {
        var sel = Selection.activeGameObject;
        if (sel != null && sel.GetComponent<VoxModel>() == null && sel.GetComponentInParent<VoxModel>() == null)
            return sel;

        foreach (var go in Object.FindObjectsOfType<GameObject>())
        {
            if (go.name.Equals(RootName, System.StringComparison.OrdinalIgnoreCase) && go.GetComponent<VoxModel>() == null)
                return go;
        }
        var created = new GameObject(RootName);
        Undo.RegisterCreatedObjectUndo(created, "Create city root");
        return created;
    }

    /// <summary>沿用场景里 city-all 那台模型的体素世界缩放，保证新旧两套尺寸一致。</summary>
    static float ResolveFaceScale()
    {
        foreach (var m in Object.FindObjectsOfType<VoxModel>())
        {
            if (m.voxFilePath != null && m.voxFilePath.Contains("city-all"))
                return m.voxelScale;
        }
        return 1f;
    }

    static int Normalize(int deg)
    {
        int n = ((deg % 360) + 360) % 360;
        return n;
    }
}
