Buffer<uint> NativeIndices : register(t0);
ByteAddressBuffer ReferenceIndices : register(t1);
RWBuffer<uint> Gate : register(u0);

static const uint IndexCount = 684;
static const uint ThreadCount = 128;
groupshared uint Different;

[numthreads(ThreadCount, 1, 1)]
void main(uint lane : SV_GroupIndex)
{
    uint nativeCount, referenceBytes;
    NativeIndices.GetDimensions(nativeCount);
    ReferenceIndices.GetDimensions(referenceBytes);
    const bool valid = nativeCount == IndexCount && referenceBytes == IndexCount * 4;
    if (lane == 0)
        Different = valid ? 0 : 1;
    GroupMemoryBarrierWithGroupSync();

    if (valid)
    {
        uint delta = 0;
        for (uint i = lane; i < IndexCount; i += ThreadCount)
            delta |= NativeIndices[i] ^ ReferenceIndices.Load(i * 4);
        if (delta)
            InterlockedOr(Different, 1);
    }
    GroupMemoryBarrierWithGroupSync();

    if (lane == 0)
    {
        Gate[0] = Different == 0;
        Gate[1] = 0;
        Gate[2] = 0;
        Gate[3] = 0;
    }
}
