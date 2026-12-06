Buffer<uint> NativeIndices : register(t0);
ByteAddressBuffer ReferenceIndices : register(t1);
StructuredBuffer<uint> PairReady : register(t2);
Buffer<uint> GeometryRules : register(t3);
Buffer<uint> ReplacementIndices : register(t4);
Buffer<float4> IniParams : register(t120);
RWBuffer<uint> Gate : register(u0);
RWBuffer<uint> DrawArguments : register(u1);

static const uint NativeIndexCount = 21816;
static const uint GroupWidth = 128;
static const uint StyleCount = 8;
static const uint MaxDraws = 3;
static const uint RuleWords = 1 + MaxDraws * 2;
static const uint DrawWords = 5;
groupshared uint Mismatch;

void VerifyNativeHairIndices(uint lane)
{
    uint nativeCount, referenceBytes;
    NativeIndices.GetDimensions(nativeCount);
    ReferenceIndices.GetDimensions(referenceBytes);
    const bool relevant = PairReady[0] == 1 && nativeCount == NativeIndexCount &&
        referenceBytes == NativeIndexCount * 2;
    if (lane == 0)
        Mismatch = relevant ? 0 : 1;
    GroupMemoryBarrierWithGroupSync();

    if (relevant)
    {
        uint difference = 0;
        for (uint pair = lane; pair < NativeIndexCount / 2; pair += GroupWidth)
        {
            const uint reference = ReferenceIndices.Load(pair * 4);
            difference |= NativeIndices[pair * 2] ^ (reference & 0xffff);
            difference |= NativeIndices[pair * 2 + 1] ^ (reference >> 16);
        }
        if (difference != 0)
            InterlockedOr(Mismatch, 1);
    }
    GroupMemoryBarrierWithGroupSync();
}

[numthreads(GroupWidth, 1, 1)]
void main(uint lane : SV_GroupIndex)
{
    VerifyNativeHairIndices(lane);
    if (lane != 0)
        return;

    const float3 modes = IniParams[0].xyz;
    const uint style = (modes.x == 1.0 ? 1 : 0) |
        (modes.y == 1.0 ? 2 : 0) | (modes.z == 1.0 ? 4 : 0);
    const uint row = style * RuleWords;
    uint tableWords, capacity;
    GeometryRules.GetDimensions(tableWords);
    ReplacementIndices.GetDimensions(capacity);
    uint count = 0;
    if (Mismatch == 0 && tableWords == StyleCount * RuleWords)
        count = GeometryRules[row];
    if (count > MaxDraws)
        count = 0;
    for (uint command = 0; command < count; ++command)
    {
        const uint indexCount = GeometryRules[row + 1 + command * 2];
        const uint firstIndex = GeometryRules[row + 2 + command * 2];
        if (firstIndex > capacity || indexCount == 0 || indexCount > capacity - firstIndex)
            count = 0;
    }
    Gate[0] = count != 0;
    Gate[1] = 0;
    Gate[2] = 0;
    Gate[3] = 0;

    for (uint item = 0; item < MaxDraws; ++item)
    {
        uint indexCount = 0;
        uint firstIndex = 0;
        if (item < count)
        {
            indexCount = GeometryRules[row + 1 + item * 2];
            firstIndex = GeometryRules[row + 2 + item * 2];
        }
        const uint destination = item * DrawWords;
        DrawArguments[destination] = indexCount;
        DrawArguments[destination + 1] = item < count ? 1 : 0;
        DrawArguments[destination + 2] = firstIndex;
        DrawArguments[destination + 3] = 0;
        DrawArguments[destination + 4] = 0;
    }
    DrawArguments[MaxDraws * DrawWords] = count;
}
