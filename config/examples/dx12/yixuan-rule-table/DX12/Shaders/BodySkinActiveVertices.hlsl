struct Vertex
{
    float3 position;
    float3 normal;
    float4 tangent;
};

struct Blend
{
    float4 weight;
    uint4 bone;
};

StructuredBuffer<Vertex> Position : register(t0);
StructuredBuffer<Blend> Skin : register(t1);
Buffer<float4> Palette : register(t2);
StructuredBuffer<uint> ShapeStart : register(t3);
StructuredBuffer<uint> ShapeRecord : register(t4);
StructuredBuffer<uint> ShapeSlot : register(t5);
StructuredBuffer<float3> ShapeDelta : register(t6);
Buffer<float4> PreviousPalette : register(t7);
StructuredBuffer<uint> ShapeVertexMask : register(t8);
Buffer<uint> VertexOrder : register(t9);
static const uint ActiveVertexCount = 108605;
Buffer<float4> IniParams : register(t120);
RWStructuredBuffer<Vertex> Result : register(u0);
RWStructuredBuffer<Vertex> PreviousResult : register(u1);

groupshared uint ActiveShapeMask;

uint ShapeWeightMask(float4 weights)
{
    const bool4 activeWeights = abs(weights) > 0.00001f;
    return (activeWeights.x ? 1u : 0u) |
        (activeWeights.y ? 2u : 0u) |
        (activeWeights.z ? 4u : 0u) |
        (activeWeights.w ? 8u : 0u);
}

float3 ApplyShapes(uint vertex, float3 position)
{
    uint records, slots, deltas, stride;
    ShapeRecord.GetDimensions(records, stride);
    ShapeSlot.GetDimensions(slots, stride);
    ShapeDelta.GetDimensions(deltas, stride);
    const uint limit = min(records, slots);
    const uint first = min(ShapeStart[vertex], limit);
    const uint last = min(ShapeStart[vertex + 1], limit);
    for (uint entry = first; entry < last; ++entry)
    {
        const uint slot = ShapeSlot[entry];
        if (slot >= 20 || ((ActiveShapeMask >> slot) & 1u) == 0)
            continue;
        const uint record = ShapeRecord[entry];
        if (record < deltas)
            position += ShapeDelta[record] * IniParams[100 + slot / 4][slot % 4];
    }
    return position;
}

float3 Rotate(float3 direction, float4 x, float4 y, float4 z)
{
    return float3(dot(x.xyz, direction), dot(y.xyz, direction), dot(z.xyz, direction));
}

float3 NormalizeNonZero(float3 value)
{
    const float squared = dot(value, value);
    return squared > 1e-16 ? value * rsqrt(squared) : value;
}

Vertex SkinVertex(Vertex input, Blend blend, Buffer<float4> palette, uint bones)
{
    Vertex output = (Vertex)0;
    output.tangent.w = input.tangent.w;
    [unroll]
    for (uint i = 0; i < 4; ++i)
    {
        const uint bone = blend.bone[i];
        const float weight = blend.weight[i];
        if (!weight || bone >= bones / 3)
            continue;
        const float4 x = palette[bone * 3];
        const float4 y = palette[bone * 3 + 1];
        const float4 z = palette[bone * 3 + 2];
        output.position += weight * (Rotate(input.position, x, y, z) + float3(x.w, y.w, z.w));
        output.normal += weight * Rotate(input.normal, x, y, z);
        output.tangent.xyz += weight * Rotate(input.tangent.xyz, x, y, z);
    }
    output.normal = NormalizeNonZero(output.normal);
    output.tangent.xyz = NormalizeNonZero(output.tangent.xyz);
    return output;
}


[numthreads(64, 1, 1)]
void main(uint3 id : SV_DispatchThreadID, uint lane : SV_GroupIndex)
{
    // All lanes see the same set of active weights, including partial groups.
    if (lane == 0)
    {
        uint mask = 0;
        [unroll]
        for (uint block = 0; block < 5; ++block)
            mask |= ShapeWeightMask(IniParams[100 + block]) << (block * 4);
        ActiveShapeMask = mask;
    }
    GroupMemoryBarrierWithGroupSync();

    uint vertices, blends, ranges, currentEntries, previousEntries, currentBones, previousBones, stride;
    Position.GetDimensions(vertices, stride);
    Skin.GetDimensions(blends, stride);
    ShapeStart.GetDimensions(ranges, stride);
    Result.GetDimensions(currentEntries, stride);
    PreviousResult.GetDimensions(previousEntries, stride);
    Palette.GetDimensions(currentBones);
    PreviousPalette.GetDimensions(previousBones);
    uint orderCount;
    VertexOrder.GetDimensions(orderCount);
    if (id.x >= orderCount)
        return;
    const uint vertex = VertexOrder[id.x];
    if (id.x >= ActiveVertexCount)
    {
        if (vertex < currentEntries)
            Result[vertex] = (Vertex)0;
        if (vertex < previousEntries)
            PreviousResult[vertex] = (Vertex)0;
        return;
    }
    if (vertex >= min(vertices, blends) || vertex + 1 >= ranges || vertex >= max(currentEntries, previousEntries))
        return;

    Vertex input = Position[vertex];
    [branch]
    if (ActiveShapeMask != 0)
    {
        uint masks, maskStride;
        ShapeVertexMask.GetDimensions(masks, maskStride);
        if (masks != ranges - 1 || (ShapeVertexMask[vertex] & ActiveShapeMask) != 0)
            input.position = ApplyShapes(vertex, input.position);
    }
    const Blend blend = Skin[vertex];
    if (vertex < currentEntries)
        Result[vertex] = SkinVertex(input, blend, Palette, currentBones);
    if (vertex < previousEntries)
        PreviousResult[vertex] = SkinVertex(input, blend, PreviousPalette, previousBones);
}
