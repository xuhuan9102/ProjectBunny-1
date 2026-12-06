#include "HairGpuHistory.hlsli"

StructuredBuffer<NativeVertex> Current : register(t0);
StructuredBuffer<NativeVertex> Previous : register(t1);
StructuredBuffer<Bone> HeadReference : register(t2);
RWStructuredBuffer<Bone> Selected : register(u0);
globallycoherent RWByteAddressBuffer History : register(u1);
RWStructuredBuffer<uint> Ready : register(u2);
RWStructuredBuffer<Bone> SkinMemo : register(u3);

static const uint MemoPaletteRows = 2 * (HairBones + HeadBones);
groupshared uint MemoValid;
groupshared uint NeedsSkin;

groupshared uint SelectedAddress[11];
groupshared uint MatchCount[11];
groupshared uint3 CurrentSignature;
groupshared uint3 PreviousSignature;
groupshared Bone CurrentAnchor;
groupshared Bone PreviousAnchor;
groupshared uint DifferentHeadPalette[2];

Bone ReadBone(uint slotAddress, uint row)
{
    const uint address = slotAddress + HeaderBytes + row * 64;
    Bone bone;
    bone.x = asfloat(History.Load4(address));
    bone.y = asfloat(History.Load4(address + 16));
    bone.z = asfloat(History.Load4(address + 32));
    bone.translation = asfloat(History.Load4(address + 48));
    return bone;
}

uint MatchHead(uint address, uint headAge, uint hairAge, Bone head, Bone hair, uint exactSlot)
{
    if (headAge + 1 < hairAge || headAge > hairAge + 1 || !SameAnchor(hair, head))
        return 0;
    // Keep the same epoch first, then the immediately preceding epoch.
    uint slot = exactSlot;
    if (headAge != hairAge)
        slot += headAge > hairAge ? 1 : 2;
    InterlockedAdd(MatchCount[slot], 1);
    InterlockedMax(SelectedAddress[slot], address);
    return slot;
}

uint PreferredHeadMatch(uint exactSlot)
{
    if (MatchCount[exactSlot] != 0)
        return exactSlot;
    return MatchCount[exactSlot + 1] != 0 ? exactSlot + 1 : exactSlot + 2;
}

bool SameHeadPalette(uint first, uint second)
{
    for (uint row = 0; row < HeadBones; ++row)
    {
        const Bone a = ReadBone(first, row);
        const Bone b = ReadBone(second, row);
        // The fused skinning shader reads only the xyz components.
        if (any(a.x.xyz != b.x.xyz) || any(a.y.xyz != b.y.xyz) ||
            any(a.z.xyz != b.z.xyz) || any(a.translation.xyz != b.translation.xyz))
            return false;
    }
    return true;
}

float4x4 Transform(Bone bone)
{
    return float4x4(float4(bone.x.xyz, 0), float4(bone.y.xyz, 0),
        float4(bone.z.xyz, 0), float4(bone.translation.xyz, 1));
}

Bone FromTransform(float4x4 transform)
{
    Bone bone;
    bone.x = transform[0];
    bone.y = transform[1];
    bone.z = transform[2];
    bone.translation = transform[3];
    return bone;
}

Bone RestoreHead(uint row, Bone anchor, uint otherHead, bool otherValid)
{
    float4x4 local = Transform(HeadReference[row]);
    if (otherValid)
    {
        const Bone root = ReadBone(otherHead, 0);
        const float3 x = root.x.xyz;
        const float3 y = root.y.xyz;
        const float3 z = root.z.xyz;
        const float3 cofX = cross(y, z);
        const float3 cofY = cross(z, x);
        const float3 cofZ = cross(x, y);
        const float det = dot(x, cofX);
        if (abs(det) > 1e-6 && isfinite(det))
        {
            const float3x3 inverseBasis = transpose(float3x3(cofX, cofY, cofZ)) / det;
            const float3 inverseTranslation = -mul(root.translation.xyz, inverseBasis);
            const float4x4 inverseRoot = float4x4(float4(inverseBasis[0], 0), float4(inverseBasis[1], 0),
                float4(inverseBasis[2], 0), float4(inverseTranslation, 1));
            local = mul(Transform(ReadBone(otherHead, row)), inverseRoot);
        }
    }
    return FromTransform(mul(local, Transform(anchor)));
}

// Keep pose matching unchanged. Compare the exact components that skinning
// reads, including the reconstructed head and previous-pose rows.
void StoreSelectedBone(uint index, Bone value)
{
    Selected[index] = value;
    if (MemoValid == 0)
        return;
    const Bone saved = SkinMemo[index];
    if (!all(asuint(saved.x.xyz) == asuint(value.x.xyz)) ||
        !all(asuint(saved.y.xyz) == asuint(value.y.xyz)) ||
        !all(asuint(saved.z.xyz) == asuint(value.z.xyz)) ||
        !all(asuint(saved.translation.xyz) == asuint(value.translation.xyz)))
        InterlockedOr(NeedsSkin, 1);
}

[numthreads(128, 1, 1)]
void main(uint lane : SV_GroupIndex)
{
    if (lane < 11)
    {
        SelectedAddress[lane] = 0;
        MatchCount[lane] = 0;
    }

    if (lane == 0)
    {
        uint3 current = uint3(2166136261u, 0x85ebca6bu, 0x9e3779b9u);
        uint3 previous = current;
        for (uint i = 0; i < SampleRows; ++i)
        {
            current = ExtendSignature(current, Current[i].position);
            previous = ExtendSignature(previous, Previous[i].position);
        }
        CurrentSignature = current;
        PreviousSignature = previous;
        Ready[0] = 0;
        Ready[1] = 0;
        MemoValid = SkinMemo[MemoPaletteRows].x.x == 1.0f;
        NeedsSkin = 1 - MemoValid;
        DifferentHeadPalette[0] = 0;
        DifferentHeadPalette[1] = 0;
    }
    GroupMemoryBarrierWithGroupSync();

    const uint hairAddress = SlotAddress(Hair, lane);
    const uint4 hairStamp = History.Load4(hairAddress);
    const uint age = Frame - hairStamp.x;
    if (age <= 2 && IsFrame(hairStamp, hairStamp.x))
    {
        const uint3 signature = History.Load3(hairAddress + 16);
        if (age <= 1 && all(signature == CurrentSignature))
        {
            InterlockedAdd(MatchCount[age], 1);
            InterlockedMax(SelectedAddress[age], hairAddress);
        }
        if (all(signature == PreviousSignature))
        {
            InterlockedAdd(MatchCount[age + 2], 1);
            InterlockedMax(SelectedAddress[age + 2], hairAddress);
        }
    }
    GroupMemoryBarrierWithGroupSync();

    // The renderer can draw the last published pose again without dispatching skinning.
    // Reuse it only if the current native sample identifies exactly one palette.
    const uint currentAge = MatchCount[0] == 0 ? 1 : 0;
    if (MatchCount[currentAge] != 1)
        return;
    const uint currentAddress = SelectedAddress[currentAge];

    // Match the actual previous vertex stream. Both streams can refer to the
    // same producer epoch when an additional draw reuses the native geometry.
    uint previousAge = currentAge + 1;
    if (MatchCount[previousAge + 2] == 0)
        previousAge = currentAge;
    const bool previousHairValid = MatchCount[previousAge + 2] == 1;
    const uint previousAddress = previousHairValid ? SelectedAddress[previousAge + 2] : currentAddress;
    if (lane == 0)
    {
        CurrentAnchor = ReadBone(currentAddress, 1);
        PreviousAnchor = ReadBone(previousAddress, 1);
    }
    GroupMemoryBarrierWithGroupSync();

    const uint headAddress = SlotAddress(Head, lane);
    const uint4 headStamp = History.Load4(headAddress);
    const uint headAge = Frame - headStamp.x;
    uint currentMatch = 0;
    uint previousMatch = 0;
    if (headAge <= 3 && IsFrame(headStamp, headStamp.x))
    {
        const Bone headAnchor = ReadBone(headAddress, 0);
        currentMatch = MatchHead(headAddress, headAge, currentAge, headAnchor, CurrentAnchor, 5);
        if (previousHairValid)
            previousMatch = MatchHead(headAddress, headAge, previousAge, headAnchor, PreviousAnchor, 8);
    }
    GroupMemoryBarrierWithGroupSync();

    const uint currentHeadMatch = PreferredHeadMatch(5);
    const uint previousHeadMatch = PreferredHeadMatch(8);
    const uint currentHead = SelectedAddress[currentHeadMatch];
    const uint matchedPreviousHead = SelectedAddress[previousHeadMatch];
    if (currentMatch == currentHeadMatch && headAddress != currentHead &&
        !SameHeadPalette(headAddress, currentHead))
        InterlockedOr(DifferentHeadPalette[0], 1);
    if (previousMatch == previousHeadMatch && headAddress != matchedPreviousHead &&
        !SameHeadPalette(headAddress, matchedPreviousHead))
        InterlockedOr(DifferentHeadPalette[1], 1);
    GroupMemoryBarrierWithGroupSync();

    // The owner palette determines whether the entire hair mesh can be drawn.
    // A missing head donor only affects the donor joints of that pose.
    const bool currentHeadValid = MatchCount[currentHeadMatch] != 0 && DifferentHeadPalette[0] == 0;
    const bool previousHeadValid = previousHairValid &&
        MatchCount[previousHeadMatch] != 0 && DifferentHeadPalette[1] == 0;
    if (lane < HairBones)
    {
        StoreSelectedBone(lane, ReadBone(currentAddress, lane));
        StoreSelectedBone(HairBones + HeadBones + lane, ReadBone(previousAddress, lane));
    }
    if (lane < HeadBones)
    {
        Bone current;
        if (currentHeadValid)
            current = ReadBone(currentHead, lane);
        else
            current = RestoreHead(lane, CurrentAnchor, matchedPreviousHead, previousHeadValid);
        Bone previous = current;
        if (previousHairValid)
        {
            if (previousHeadValid)
                previous = ReadBone(matchedPreviousHead, lane);
            else
                previous = RestoreHead(lane, PreviousAnchor, currentHead, currentHeadValid);
        }
        StoreSelectedBone(HairBones + lane, current);
        StoreSelectedBone(2 * HairBones + HeadBones + lane, previous);
    }
    GroupMemoryBarrierWithGroupSync();
    if (lane == 0)
    {
        Ready[0] = 1;
        Ready[1] = NeedsSkin;
    }
}
