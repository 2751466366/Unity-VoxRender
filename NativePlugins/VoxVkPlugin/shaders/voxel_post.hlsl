// ============================================================================
//  voxel_post.hlsl — 后处理 Bloom（Vulkan Compute → SPIR-V）
//
//  单入口 CSMain + push constant g_Mode 分支（dispatch 间 uniform，无分歧代价）：
//    0 = 阈值 + 13-tap 下采样   srcA(最终颜色图)      → dst(mip0, 1/2)
//    1 = 13-tap 下采样          srcA(mip i-1)         → dst(mip i)
//    2 = 9-tap tent 上采样合并  dst(mip i) = srcB(mip i) + tent(srcA(mip i+1))
//    3 = 原地合成               dst = srcA(base) + intensity * bilinear(srcB(mip0))
//
//  绑定：u0 / u1 / u2 → binding 0 / 1 / 2（VoxVkPost.cpp 描述符布局一一对应）
//  push constant：24 字节 = mode + threshold + softKnee + intensity + dstW + dstH
//
//  注意：
//    - mode 2/3 里 dst 与 src 是同一张图/同一 mip：每个 invocation 只读写自己那个
//      texel（邻域采样全部落在较小的那张图上），无跨线程读写竞态；
//    - 全部用 texelFetch + 手写 bilinear/tent，不依赖 sampler，图像全程 GENERAL 布局。
// ============================================================================

RWTexture2D<float4> g_SrcA : register(u0);
RWTexture2D<float4> g_SrcB : register(u1);
RWTexture2D<float4> g_Dst  : register(u2);

struct PostPC
{
    int   mode;
    float threshold;
    float softKnee;
    float intensity;
    float dstW;
    float dstH;
};
[[vk::push_constant]] PostPC g_PC;

// ---------------------------------------------------------------------------
//  手写 bilinear（texelFetch，clamp-to-edge）
// ---------------------------------------------------------------------------
float4 SampleBilinear(RWTexture2D<float4> tex, float2 pos)
{
    uint tw, th;
    tex.GetDimensions(tw, th);
    int2 maxI = int2((int)tw - 1, (int)th - 1);

    float2 fl = floor(pos);
    float2 f  = pos - fl;
    int2 i0 = clamp(int2(fl), int2(0, 0), maxI);
    int2 i1 = clamp(int2(fl) + 1, int2(0, 0), maxI);

    float4 c00 = tex.Load(int3(i0.x, i0.y, 0));
    float4 c10 = tex.Load(int3(i1.x, i0.y, 0));
    float4 c01 = tex.Load(int3(i0.x, i1.y, 0));
    float4 c11 = tex.Load(int3(i1.x, i1.y, 0));
    return lerp(lerp(c00, c10, f.x), lerp(c01, c11, f.x), f.y);
}

// ---------------------------------------------------------------------------
//  HDR 软阈值（Karis/UE 风格 soft knee）：只保留超过阈值的亮度贡献
// ---------------------------------------------------------------------------
float4 ApplyThreshold(float4 c)
{
    float br = max(c.r, max(c.g, c.b));
    float knee = max(g_PC.threshold * g_PC.softKnee, 1e-4);
    float soft = clamp(br - g_PC.threshold + knee, 0.0, 2.0 * knee);
    soft = soft * soft / (4.0 * knee + 1e-4);
    float contrib = max(soft, br - g_PC.threshold) / max(br, 1e-4);
    return float4(c.rgb * contrib, 1.0);
}

// ---------------------------------------------------------------------------
//  13-tap 下采样（与 COD/UE Bloom 同款权重：中心 0.125，内圈 0.125×4，轴 0.0625×4，角 0.03125×4）
//  偏移单位 = 源图像 texel
// ---------------------------------------------------------------------------
float4 Downsample13(RWTexture2D<float4> tex, float2 srcPos, bool thresh)
{
    float4 sum;
    float4 s;

    #define TAP(ox, oy, w) \
        s = SampleBilinear(tex, srcPos + float2((ox), (oy))); \
        if (thresh) s = ApplyThreshold(s); \
        sum += s * (w);

    sum = 0.0;
    TAP(-2.0, -2.0, 0.03125)
    TAP( 0.0, -2.0, 0.0625)
    TAP( 2.0, -2.0, 0.03125)
    TAP(-2.0,  0.0, 0.0625)
    TAP( 0.0,  0.0, 0.125)
    TAP( 2.0,  0.0, 0.0625)
    TAP(-2.0,  2.0, 0.03125)
    TAP( 0.0,  2.0, 0.0625)
    TAP( 2.0,  2.0, 0.03125)
    TAP(-1.0, -1.0, 0.125)
    TAP( 1.0, -1.0, 0.125)
    TAP(-1.0,  1.0, 0.125)
    TAP( 1.0,  1.0, 0.125)
    #undef TAP
    return sum;
}

// ---------------------------------------------------------------------------
//  9-tap tent 上采样
// ---------------------------------------------------------------------------
float4 Upsample9(RWTexture2D<float4> tex, float2 srcPos)
{
    float4 sum = 0.0;
    const float w1[3] = { 1.0, 2.0, 1.0 };
    for (int dy = -1; dy <= 1; ++dy)
    {
        for (int dx = -1; dx <= 1; ++dx)
        {
            float w = w1[dx + 1] * w1[dy + 1] / 16.0;
            sum += SampleBilinear(tex, srcPos + float2((float)dx, (float)dy)) * w;
        }
    }
    return sum;
}

[numthreads(8, 8, 1)]
void CSMain(uint3 tid : SV_DispatchThreadID)
{
    uint2 dstSize = uint2((uint)g_PC.dstW, (uint)g_PC.dstH);
    if (tid.x >= dstSize.x || tid.y >= dstSize.y) return;

    uint2 px = tid.xy;
    int3  ip = int3((int)px.x, (int)px.y, 0);

    if (g_PC.mode == 0 || g_PC.mode == 1)
    {
        // 下采样：按 dst 像素中心映射到 src 坐标（scale ≈ 2）
        uint sw, sh;
        g_SrcA.GetDimensions(sw, sh);
        float2 scale = float2((float)sw / g_PC.dstW, (float)sh / g_PC.dstH);
        float2 srcPos = (float2(px) + 0.5) * scale - 0.5;
        g_Dst[px] = Downsample13(g_SrcA, srcPos, g_PC.mode == 0);
        return;
    }

    if (g_PC.mode == 2)
    {
        // 上采样合并：dst/srcB 同像素（mip i），邻域只读较小一级（srcA = mip i+1）
        uint aw, ah;
        g_SrcA.GetDimensions(aw, ah);
        float2 scale = float2((float)aw / g_PC.dstW, (float)ah / g_PC.dstH);
        float2 srcPos = (float2(px) + 0.5) * scale - 0.5;

        float4 low = Upsample9(g_SrcA, srcPos);
        float4 cur = g_SrcB.Load(ip);
        g_Dst[px] = cur + low;
        return;
    }

    // mode 3：原地合成 dst = base + intensity * bilinear(bloom mip0)
    float4 base = g_SrcA.Load(ip);

    uint bw, bh;
    g_SrcB.GetDimensions(bw, bh);
    float2 uv = (float2(px) + 0.5) / float2(g_PC.dstW, g_PC.dstH);
    float2 bp = uv * float2((float)bw, (float)bh) - 0.5;
    float4 bloom = SampleBilinear(g_SrcB, bp);

    g_Dst[px] = float4(base.rgb + bloom.rgb * g_PC.intensity, base.a);
}
