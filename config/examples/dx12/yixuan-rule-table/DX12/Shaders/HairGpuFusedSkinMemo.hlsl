struct Bone
{
    float4 x;
    float4 y;
    float4 z;
    float4 translation;
};

struct Vertex
{
    float3 position;
    float3 normal;
    float4 tangent;
};

struct Blend
{
    float4 weight;
    uint4 joint;
};

StructuredBuffer<Vertex> Vertices : register(t0);
StructuredBuffer<Blend> Weights : register(t1);
Buffer<uint> JointSource : register(t2);
StructuredBuffer<Bone> Palettes : register(t3);
StructuredBuffer<uint> PairReady : register(t4);
RWBuffer<float> CurrentVertices : register(u0);
RWBuffer<float> PreviousVertices : register(u1);
RWStructuredBuffer<Bone> SkinMemo : register(u2);

static const uint MemoPaletteRows = 182;

void Accumulate(inout Vertex result, Vertex vertex, Bone bone, float weight)
{
    const float3x3 basis = float3x3(bone.x.xyz, bone.y.xyz, bone.z.xyz);
    result.position += weight * (mul(vertex.position, basis) + bone.translation.xyz);
    result.normal += weight * mul(vertex.normal, basis);
    result.tangent.xyz += weight * mul(vertex.tangent.xyz, basis);
}

float3 UnitDirection(float3 direction)
{
    const float lengthOfDirection = length(direction);
    return lengthOfDirection > 1e-8f ? direction / lengthOfDirection : direction;
}

void WriteVertex(RWBuffer<float> output, uint index, Vertex vertex, float handedness)
{
    const uint start = index * 10;
    const float3 normal = UnitDirection(vertex.normal);
    const float3 tangent = UnitDirection(vertex.tangent.xyz);
    output[start] = vertex.position.x;
    output[start + 1] = vertex.position.y;
    output[start + 2] = vertex.position.z;
    output[start + 3] = normal.x;
    output[start + 4] = normal.y;
    output[start + 5] = normal.z;
    output[start + 6] = tangent.x;
    output[start + 7] = tangent.y;
    output[start + 8] = tangent.z;
    output[start + 9] = handedness;
}

[numthreads(64, 1, 1)]
void main(uint index : SV_DispatchThreadID)
{
    if (PairReady[0] != 1 || PairReady[1] == 0)
        return;

    // Commit the memo in the dispatch that writes the vertices. A failed
    // skin dispatch therefore cannot advertise an output it did not record.
    if (index < MemoPaletteRows)
        SkinMemo[index] = Palettes[index];
    if (index == 0)
    {
        Bone valid = (Bone)0;
        valid.x.x = 1.0f;
        SkinMemo[MemoPaletteRows] = valid;
    }

    uint vertexCount, stride;
    Vertices.GetDimensions(vertexCount, stride);
    if (index >= vertexCount)
        return;

    const Vertex input = Vertices[index];
    const Blend blend = Weights[index];
    Vertex current = (Vertex)0;
    Vertex previous = (Vertex)0;
    [unroll]
    for (uint influence = 0; influence < 4; ++influence)
    {
        const float weight = blend.weight[influence];
        if (weight == 0)
            continue;
        const uint source = JointSource[blend.joint[influence]];
        const uint row = source & 0x7fffffffu;
        if ((source & 0x80000000u) == 0)
        {
            Accumulate(current, input, Palettes[row], weight);
            Accumulate(previous, input, Palettes[91 + row], weight);
        }
        else
        {
            Accumulate(current, input, Palettes[83 + row], weight);
            Accumulate(previous, input, Palettes[174 + row], weight);
        }
    }
    WriteVertex(CurrentVertices, index, current, input.tangent.w);
    WriteVertex(PreviousVertices, index, previous, input.tangent.w);
}
