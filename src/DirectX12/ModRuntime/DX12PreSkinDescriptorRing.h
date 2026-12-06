#pragma once

#include <d3d12.h>

bool EnsurePreSkinDescriptorRingLocked(ID3D12Device *device, ID3D12GraphicsCommandList *commandList,
	UINT requiredDescriptors, D3D12_CPU_DESCRIPTOR_HANDLE *cpuBase, D3D12_GPU_DESCRIPTOR_HANDLE *gpuBase,
	UINT *increment, ID3D12DescriptorHeap **heapOut);
void RetainPreSkinDescriptorHeapForCommandList(ID3D12GraphicsCommandList *commandList,
	ID3D12DescriptorHeap *heap);
void RetirePreSkinDescriptorHeap(ID3D12DescriptorHeap *heap);
