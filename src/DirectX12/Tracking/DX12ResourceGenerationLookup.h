#pragma once

#include <d3d12.h>
#include <span>

struct DX12ResourceGenerationQuery
{
	ID3D12Resource *resource;
	D3D12_RESOURCE_DIMENSION dimension;
	UINT64 generation;
};

// Resolve live allocation identities while holding the tracker lock once.
void DX12LookupResourceGenerations(std::span<DX12ResourceGenerationQuery> queries);
