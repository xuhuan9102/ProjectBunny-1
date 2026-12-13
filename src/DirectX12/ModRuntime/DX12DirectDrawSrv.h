#pragma once

#include <memory>
#include <span>
#include <vector>

using DX12DirectDrawPatchList = std::vector<DX12ModIaReplacement::DrawSrvTablePatch>;

inline DX12DirectDrawPatchList &DX12WriteDirectDrawPatches(std::shared_ptr<DX12DirectDrawPatchList> &patches)
{
	if (!patches)
		patches = std::make_shared<DX12DirectDrawPatchList>();
	else if (patches.use_count() != 1)
		patches = std::make_shared<DX12DirectDrawPatchList>(*patches);
	return *patches;
}
struct DX12DirectDrawPassLayout
{
	UINT colorTargets = UINT_MAX;
	UINT depthFormat = DXGI_FORMAT_UNKNOWN;
	UINT depthWrite = D3D12_DEPTH_WRITE_MASK_ZERO;
	UINT64 pixelTextures = 0;
	bool pixelReflected = false;
};

DX12DirectDrawPassLayout DX12GetDirectDrawPassLayout(ID3D12PipelineState *pipeline);
Microsoft::WRL::ComPtr<ID3D12Resource> DX12SampleDrawVertexRows(ID3D12Device *device,
	ID3D12GraphicsCommandList *list, const D3D12_VERTEX_BUFFER_VIEW &view);
Microsoft::WRL::ComPtr<ID3D12Resource> DX12SampleDrawIndices(ID3D12Device *device,
	ID3D12GraphicsCommandList *list, UINT firstIndex, UINT indexCount);
void DX12ConfigureRecordedBufferPool(const Bunny::IniDocument &ini, const wchar_t *mainPath,
	std::vector<std::wstring> &warnings);
void DX12ResetRecordedStreamBuffers(ID3D12CommandAllocator *allocator);
Microsoft::WRL::ComPtr<ID3D12Resource> DX12AcquireRecordedComputeBuffer(ID3D12Device *device,
	ID3D12GraphicsCommandList *list, UINT64 bytes);
Microsoft::WRL::ComPtr<ID3D12Resource> DX12AcquireRecordedDrawArgumentPage(ID3D12Device *device,
	ID3D12GraphicsCommandList *list, bool allowBoundsWrite = false);
bool DX12QueueDirectDrawTexture(ID3D12Device *device, ID3D12GraphicsCommandList *list,
	const Bunny::CommandListTarget &target, const std::wstring &resourceName, UINT64 generation,
	std::shared_ptr<DX12DirectDrawPatchList> &patches);
bool DX12QueueDirectDrawView(const DX12CurrentShaderResourceBinding &binding,
	const std::shared_ptr<const DX12TextureView> &view, const std::wstring &name,
	std::shared_ptr<DX12DirectDrawPatchList> &patches);
std::shared_ptr<const DX12DirectDrawBatch> DX12PrepareDirectDraw(
	ID3D12GraphicsCommandList *list, const DX12ModIaReplacement::DrawCall &draw);
std::shared_ptr<const DX12DirectDrawBatch> DX12PrepareDirectDrawGroup(
	ID3D12GraphicsCommandList *list, std::span<const DX12ModIaReplacement::DrawCall> draws);
void DX12BindDirectDrawBatch(ID3D12GraphicsCommandList *list, const DX12DirectDrawBatch &batch, size_t draw);
void DX12RestoreDirectDrawBatch(ID3D12GraphicsCommandList *list, const DX12DirectDrawBatch &batch);
#ifdef PROJECTBUNNY_DX12_AUDIT
void DX12AuditStoreDirectDrawPatch(std::shared_ptr<DX12DirectDrawPatchList> &patches,
	DX12ModIaReplacement::DrawSrvTablePatch patch);
Microsoft::WRL::ComPtr<ID3D12Resource> DX12AuditAcquireRecordedStreamBuffer(ID3D12Device *device,
	ID3D12GraphicsCommandList *list, UINT64 bytes);
bool DX12AuditResolveDirectSrvSlot(ID3D12Device *device, ID3D12GraphicsCommandList *list,
	ID3D12DescriptorHeap *heap, const DX12ModIaReplacement::DrawSrvTablePatch &patch,
	D3D12_GPU_DESCRIPTOR_HANDLE &handle);
#endif
