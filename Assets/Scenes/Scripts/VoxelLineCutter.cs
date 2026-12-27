using System.Collections.Generic;
using UnityEngine;

/// <summary>
/// 左键划线删除（体素线切割）：
///   按下左键记录屏幕起点 → 拖动显示预览直线 → 松开时按屏幕线段采样射线，
///   每条射线在 VoxelWorld 上做 CPU DDA 删穿沿途所有占据体素（只清 occ 位，不重建 AS）。
///
/// 同步链路：
///   - GPU：VoxPathTracer.NotifyVoxelRemoved（RT_EVENT_UPDATE_VOXELS 只改砖 occ 位；AS 不动）
///   - 自发光：NotifyVoxelRemoved 命中发光体素时 VoxPathTracer 自动重建 NEE 光源表（UPDATE_EMISSIVE）
///   - 碰撞体：被删体素所在的脏砖由 VoxelIslandManager 分帧（预算）交给 CameraController 重建 BoxCollider
///   - 失稳岛：VoxelIslandManager.OnVoxelsRemoved（入队 → 分帧连通性分析 → 动态岛脱离 + PhysX 自由落体）
///   - 时域：可选 CameraRender.ResetAccumulation（纯累积回退路径消残影；DLSS 不需要）
///
/// 约定：右键按住（CameraController 转向中）时忽略左键；光标锁定时（准星）起终点取屏幕中心。
/// </summary>
[RequireComponent(typeof(Camera))]
public class VoxelLineCutter : MonoBehaviour
{
    [Header("划线删除")]
    [Tooltip("删除总开关")]
    public bool enableCutting = true;

    [Tooltip("屏幕线段采样步长（像素）；越小采样射线越密")]
    public float sampleStepPixels = 4f;

    [Tooltip("切缝粗细（体素格半径）：0 = 单格宽（1 格），1 = 3 格宽，2 = 5 格宽，以此类推（越大越耗 CPU）")]
    public int cutRadius = 0;

    [Tooltip("单次划线采样射线数上限（防异常）")]
    public int maxSamples = 4096;

    [Tooltip("删除后重置时域累积（无 DLSS 回退路径消除残影；DLSS 下不需要，会闪一下）")]
    public bool resetAccumulation = false;

    [Tooltip("打印删除日志")]
    public bool verboseLogging = true;

    [Header("预览线")]
    public Color previewColor = new Color(1f, 0.35f, 0.35f, 0.9f);
    public float previewWidth = 2f;

    private Camera _cam;
    private CameraRender _cameraRender;
    private CameraController _cameraController;
    private VoxelIslandManager _islandManager;

    private bool _dragging;
    private Vector2 _startScreen;
    private Vector2 _curScreen;

    private readonly List<Vector3Int> _removed = new List<Vector3Int>(1024);
    private Texture2D _lineTex;

    private void Awake()
    {
        _cam = GetComponent<Camera>();
        _cameraRender = GetComponent<CameraRender>();
        _cameraController = GetComponent<CameraController>();
        // 失稳岛管理器：场景里没挂就自动补（与相机同物体）
        _islandManager = GetComponent<VoxelIslandManager>();
        if (_islandManager == null) _islandManager = gameObject.AddComponent<VoxelIslandManager>();
    }

    private void OnDisable()
    {
        _dragging = false;
        if (_lineTex != null)
        {
            Destroy(_lineTex);
            _lineTex = null;
        }
    }

    private void Update()
    {
        if (!enableCutting) { _dragging = false; return; }

        VoxelWorld world = VoxelWorld.Active;
        if (world == null) { _dragging = false; return; }

        // 右键按住：留给 CameraController 转向，期间忽略左键（防误删）
        if (Input.GetMouseButton(1)) { _dragging = false; return; }

        if (Input.GetMouseButtonDown(0))
        {
            _dragging = true;
            _startScreen = CurrentScreenPoint();
            _curScreen = _startScreen;
        }
        else if (_dragging)
        {
            if (Input.GetMouseButton(0))
            {
                _curScreen = CurrentScreenPoint();
            }
            else if (Input.GetMouseButtonUp(0))
            {
                _curScreen = CurrentScreenPoint();
                _dragging = false;
                ExecuteCut(world, _startScreen, _curScreen);
            }
        }
    }

    /// <summary>当前拾取用屏幕点：光标锁定时退化为屏幕中心准星。</summary>
    private static Vector2 CurrentScreenPoint()
    {
        if (Cursor.lockState == CursorLockMode.Locked)
            return new Vector2(Screen.width * 0.5f, Screen.height * 0.5f);
        return Input.mousePosition;
    }

    private void ExecuteCut(VoxelWorld world, Vector2 a, Vector2 b)
    {
        if (_cam == null || world == null) return;

        var sw = System.Diagnostics.Stopwatch.StartNew();

        float pxLen = Vector2.Distance(a, b);
        float step = Mathf.Max(0.5f, sampleStepPixels);
        int n = Mathf.Clamp(Mathf.CeilToInt(pxLen / step), 0, Mathf.Max(1, maxSamples) - 1) + 1;

        // 删到活跃包围盒边界即可（DDA 内部走出包围盒也会停）
        Vector3 boxSize = world.WorldMax - world.WorldMin;
        float maxDist = Mathf.Max(1f, boxSize.magnitude + Mathf.Abs(world.VoxelScale) + 1f);

        _removed.Clear();
        int radius = Mathf.Max(0, cutRadius);
        for (int i = 0; i < n; i++)
        {
            float t = (n <= 1) ? 0f : (float)i / (n - 1);
            Vector2 sp = Vector2.Lerp(a, b, t);
            Ray ray = _cam.ScreenPointToRay(new Vector3(sp.x, sp.y, 0f));
            world.RemoveAlongRay(ray.origin, ray.direction, maxDist, _removed, radius);
        }

        if (_removed.Count == 0)
        {
            if (verboseLogging)
                Debug.Log($"[VoxelLineCutter] 划线未命中体素（采样射线={n}，用时={sw.ElapsedMilliseconds}ms）");
            return;
        }

        VoxPathTracer tracer = _cameraRender != null ? _cameraRender.PathTracer : null;
        if (tracer != null)
        {
            for (int i = 0; i < _removed.Count; i++)
                tracer.NotifyVoxelRemoved(_removed[i], -1);
        }

        // 切割平面法线：屏空间切割线段（a→b）的采样射线扫过的平面穿过相机，
        // 法线 = cross(两端射线方向) → 垂直于切割线且位于视平面内（给岛做推离方向）
        Ray rayA = _cam.ScreenPointToRay(new Vector3(a.x, a.y, 0f));
        Ray rayB = _cam.ScreenPointToRay(new Vector3(b.x, b.y, 0f));
        Vector3 cutNormal = Vector3.Cross(rayA.direction, rayB.direction);
        if (cutNormal.sqrMagnitude < 1e-10f) cutNormal = Vector3.zero; else cutNormal.Normalize();

        // 失稳岛管理器（Awake 自动补挂）：负责把被删体素的脏砖交给相机流式碰撞体分帧刷新，
        // 并将失稳岛分析/脱离/下落全部走分帧预算，避免大切割单帧卡顿
        if (_islandManager != null)
            _islandManager.OnVoxelsRemoved(_removed, rayA.origin, cutNormal);
        else if (_cameraController != null)
            _cameraController.NotifyVoxelsChanged(_removed);

        if (resetAccumulation && _cameraRender != null)
            _cameraRender.ResetAccumulation();

        if (verboseLogging)
            Debug.Log($"[VoxelLineCutter] 划线删除：采样射线={n}，删除体素={_removed.Count}，粗细={2 * radius + 1}格，用时={sw.ElapsedMilliseconds}ms");
    }

    private void OnGUI()
    {
        if (!_dragging) return;
        if (Event.current.type != EventType.Repaint) return;

        if (_lineTex == null)
        {
            _lineTex = new Texture2D(1, 1, TextureFormat.RGBA32, false)
            {
                hideFlags = HideFlags.HideAndDontSave,
            };
            _lineTex.SetPixel(0, 0, Color.white);
            _lineTex.Apply();
        }

        // Input.mousePosition 原点在左下，GUI 坐标原点在左上 → 翻转 Y
        Vector2 pa = new Vector2(_startScreen.x, Screen.height - _startScreen.y);
        Vector2 pb = new Vector2(_curScreen.x, Screen.height - _curScreen.y);
        Vector2 d = pb - pa;
        float len = d.magnitude;
        if (len < 0.5f) return;

        float angle = Mathf.Atan2(d.y, d.x) * Mathf.Rad2Deg;
        Matrix4x4 oldMatrix = GUI.matrix;
        Color oldColor = GUI.color;
        GUI.color = previewColor;
        GUIUtility.RotateAroundPivot(angle, pa);
        GUI.DrawTexture(new Rect(pa.x, pa.y - previewWidth * 0.5f, len, previewWidth), _lineTex);
        GUI.matrix = oldMatrix;
        GUI.color = oldColor;
    }
}
