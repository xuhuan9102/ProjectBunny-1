// DX12ResourceMapCapture: CPU-mappable registry and Map/Unmap write capture.
// Split from DX12ResourceTracking.cpp; implementation unit for its module.
#include "DX12Core.h"
#include "DX12Hooks.h"
#include "DX12Tracking.h"
#include "DX12Runtime.h"
#include "DX12Resources.h"
#include "DX12Presentation.h"
#include "DX12CommandBufferReadback.h"
#include <algorithm>
#include <chrono>
#include <atomic>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <vector>
#include <intrin.h>


// A resource can be destroyed while persistently mapped. Keep the outstanding
// maps on its registration so retirement on any thread removes them before
// the native address can be reused. Only pair calls from the same thread.
struct DX12ResourceMapTracking
{
	UINT64 thread;
	UINT subresource;
	UINT mapDepth;
	void *data;
};

struct DX12CpuMappableResource
{
	bool upload;
	std::vector<DX12ResourceMapTracking> mappings;
};

static std::mutex gCpuMappableResourceLock;
static std::unordered_map<ID3D12Resource *, DX12CpuMappableResource> gCpuMappableResources;

static UINT64 MappingThreadToken()
{
	// A Windows thread ID can be recycled while the allocation is still live.
	static std::atomic<UINT64> next{1};
	static thread_local const UINT64 token = next.fetch_add(1, std::memory_order_relaxed);
	return token;
}

void RegisterCpuMappableResource(ID3D12Resource *resource)
{
	if (!resource)
		return;
	D3D12_HEAP_PROPERTIES heap{};
	D3D12_HEAP_FLAGS flags{};
	if (FAILED(resource->GetHeapProperties(&heap, &flags)) ||
		(heap.Type != D3D12_HEAP_TYPE_UPLOAD && heap.Type != D3D12_HEAP_TYPE_READBACK) ||
		(flags & (D3D12_HEAP_FLAG_SHARED | D3D12_HEAP_FLAG_SHARED_CROSS_ADAPTER | D3D12_HEAP_FLAG_HARDWARE_PROTECTED)))
		return;
	{
		std::lock_guard lock(gCpuMappableResourceLock);
		gCpuMappableResources.try_emplace(resource, DX12CpuMappableResource{heap.Type == D3D12_HEAP_TYPE_UPLOAD, {}});
	}
	{
		static volatile LONG registerLogCounter = 0;
		if ((InterlockedIncrement(&registerLogCounter) & 0xFFF) == 1) {
			DX12_LOG("DX12BufferCaptureRegister",
				"stage=registered,resource=%p",
				resource);
		}
	}
}

void UnregisterCpuMappableResource(ID3D12Resource *resource, ID3D12Resource *canonical)
{
	DX12FrameAnalysisState::ForgetUploadSource(resource);
	if (canonical && canonical != resource)
		DX12FrameAnalysisState::ForgetUploadSource(canonical);
	std::lock_guard lock(gCpuMappableResourceLock);
	if (resource)
		gCpuMappableResources.erase(resource);
	if (canonical && canonical != resource)
		gCpuMappableResources.erase(canonical);
}

static void TrackResourceMap(ID3D12Resource *resource, UINT subresource, void *data)
{
	std::lock_guard lock(gCpuMappableResourceLock);
	auto found = gCpuMappableResources.find(resource);
	if (found == gCpuMappableResources.end())
		return;

	const UINT64 thread = MappingThreadToken();
	auto &mappings = found->second.mappings;
	for (auto &active : mappings) {
		if (active.thread == thread && active.subresource == subresource) {
			active.data = data;
			if (active.mapDepth != UINT_MAX)
				++active.mapDepth;
			return;
		}
	}
	mappings.push_back({thread, subresource, 1, data});
}

static void *TakeResourceMap(ID3D12Resource *resource, UINT subresource, bool &upload)
{
	std::lock_guard lock(gCpuMappableResourceLock);
	auto found = gCpuMappableResources.find(resource);
	if (found == gCpuMappableResources.end())
		return nullptr;

	const UINT64 thread = MappingThreadToken();
	auto &mappings = found->second.mappings;
	for (auto it = mappings.begin(); it != mappings.end(); ++it) {
		if (it->thread != thread || it->subresource != subresource)
			continue;
		upload = found->second.upload;
		void *data = it->data;
		if (--it->mapDepth == 0)
			mappings.erase(it);
		return data;
	}
	return nullptr;
}

// Content capture must not read driver-synchronized (CUDA/DLSS-shared)
// mapped memory: the read blocks until the owning CUDA context is free, but
// that context is held by the middleware call that is waiting for our Unmap
// to return (observed hung 8+ s in the page memcmp loop; no TDR). Restrict
// the capture to Unmaps issued by the game's own modules; middleware
// (nvngx_dlss, sl_*, ...) mappings are never read. The check is cached per
// module so the hot path stays cheap.
static bool CaptureAllowedForCaller(const void *caller)
{
	if (!caller)
		return false;
	HMODULE module = nullptr;
	if (!GetModuleHandleExW(
			GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
			GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
			reinterpret_cast<LPCWSTR>(caller), &module) ||
	    !module)
		return false;

	struct Entry { HMODULE module = nullptr; bool allowed = false; };
	static thread_local Entry sCache[8];
	static thread_local UINT sCacheNext = 0;
	for (const Entry &entry : sCache) {
		if (entry.module == module)
			return entry.allowed;
	}

	wchar_t name[MAX_PATH] = {};
	static const HMODULE processModule = GetModuleHandleW(nullptr);
	bool allowed = module == processModule;
	if (!allowed && GetModuleFileNameW(module, name, MAX_PATH)) {
		const wchar_t *base = wcsrchr(name, L'\\');
		base = base ? base + 1 : name;
		// Unity games can issue Unmap from shared engine and script modules.
		allowed =
			_wcsicmp(base, L"UnityPlayer.dll") == 0 ||
			_wcsicmp(base, L"GameAssembly.dll") == 0;
		if (!allowed) {
			// Rate-limited diagnostic so the guard's effect is visible in the
			// log (one line per skipped module).
			static volatile LONG skipLogCounter = 0;
			if ((InterlockedIncrement(&skipLogCounter) & 0x3FF) == 1) {
				DX12_LOG("DX12BufferCaptureSkip",
					"\"module\":\"%S\",\"allowed\":%s",
					name, allowed ? "true" : "false");
			}
		}
	}
	Entry &entry = sCache[sCacheNext++ % 8];
	entry.module = module;
	entry.allowed = allowed;
	return allowed;
}

static bool CopyUploadBytes(void *destination, const void *source, size_t bytes)
{
	__try {
		memcpy(destination, source, bytes);
		return true;
	} __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ||
		GetExceptionCode() == EXCEPTION_IN_PAGE_ERROR ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
		return false;
	}
}

bool DX12SnapshotMappedBytes(std::vector<uint8_t> &snapshot, const void *source, size_t bytes)
{
	if (!source || !bytes)
		return false;
	try {
		snapshot.resize(bytes);
	} catch (const std::bad_alloc &) {
		return false;
	}
	return CopyUploadBytes(snapshot.data(), source, bytes);
}

static bool SaveUpload(ID3D12Resource *source, UINT64 bytes, DX12FrameUpload &upload)
{
	const UINT64 session = DX12FrameAnalysisState::ReserveUpload(upload.destination, bytes);
	if (!session)
		return false;
	try {
		upload.bytes.resize(static_cast<size_t>(bytes));
	} catch (const std::bad_alloc &) {
		DX12FrameAnalysisState::FinishUpload(session, bytes, {});
		return false;
	}
	// Capture only bytes the application already made available at Unmap.
	// A second Map on a shared or concurrently used upload allocation can
	// enter the driver from a render worker while another call owns it.
	if (!DX12FrameAnalysisState::ReadUploadSource(session, source, upload.sourceOffset, upload.bytes)) {
		upload.bytes.clear();
		DX12FrameAnalysisState::FinishUpload(session, bytes, {});
		return false;
	}
	DX12FrameAnalysisState::FinishUpload(session, bytes, std::move(upload));
	return true;
}

void DX12CaptureBufferUpload(ID3D12GraphicsCommandList *list, ID3D12Resource *dst, UINT64 dstOffset,
	ID3D12Resource *src, UINT64 srcOffset, UINT64 bytes, const void *caller, bool readbackAllowed)
{
	if (!dst || !src || !bytes || !DX12FrameAnalysisState::MatchesUploadTarget(dst) || !CaptureAllowedForCaller(caller))
		return;
	const auto desc = dst->GetDesc();
	if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || dstOffset > desc.Width || bytes > desc.Width - dstOffset)
		return;
	DX12FrameUpload upload;
	upload.commandList = list;
	upload.source = src;
	upload.destination = dst;
	upload.sourceOffset = srcOffset;
	upload.destinationOffset = dstOffset;
	upload.destinationGpuVa = dst->GetGPUVirtualAddress();
	if (!SaveUpload(src, bytes, upload) && readbackAllowed)
		DX12RecordFrameProducer(list, src, D3D12_RESOURCE_STATE_COPY_SOURCE, bytes,
			0, false, std::move(upload), "buffer_copy");
}

void DX12CaptureTextureUpload(ID3D12GraphicsCommandList *list, const D3D12_TEXTURE_COPY_LOCATION &dst,
	UINT x, UINT y, UINT z, const D3D12_TEXTURE_COPY_LOCATION &src, const D3D12_BOX *box,
	const void *caller, bool readbackAllowed)
{
	if (x || y || z || !dst.pResource || !src.pResource || !DX12FrameAnalysisState::MatchesUploadTarget(dst.pResource) ||
		dst.Type != D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX || !CaptureAllowedForCaller(caller))
		return;
	auto desc = dst.pResource->GetDesc();
	if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.SampleDesc.Count != 1 ||
		(desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) ||
		DirectX::IsPlanar(desc.Format) || DirectX::IsVideo(desc.Format) ||
		!desc.MipLevels || dst.SubresourceIndex >= UINT{desc.MipLevels} * desc.DepthOrArraySize)
		return;
	const UINT mip = dst.SubresourceIndex % desc.MipLevels;
	const UINT width = static_cast<UINT>((std::max)(UINT64{1}, desc.Width >> mip));
	const UINT height = (std::max)(1u, desc.Height >> mip);
	const bool blocks = DX12TextureHashUtils::IsBlockCompressedFormat(desc.Format);
	const UINT rows = blocks ? (height + 3) / 4 : height;
	const UINT64 rowBytes = DX12TextureHashUtils::Texture2DTopMipRowBytes(desc.Format, width);
	if (!rowBytes || rowBytes > UINT_MAX)
		return;
	DX12FrameUpload upload;
	upload.commandList = list;
	upload.source = src.pResource;
	upload.destination = dst.pResource;
	upload.subresource = dst.SubresourceIndex;
	upload.surface = desc;
	upload.surface.Width = width;
	upload.surface.Height = height;
	upload.surface.MipLevels = upload.surface.DepthOrArraySize = 1;
	upload.rows = rows;
	upload.rowBytes = static_cast<UINT>(rowBytes);
	if (src.Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX) {
		const auto source = src.pResource->GetDesc();
		if (!readbackAllowed || source.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || source.Format != desc.Format ||
			source.SampleDesc.Count != 1 || !source.MipLevels || src.SubresourceIndex >= UINT{source.MipLevels} * source.DepthOrArraySize)
			return;
		const UINT sourceMip = src.SubresourceIndex % source.MipLevels;
		if ((std::max)(UINT64{1}, source.Width >> sourceMip) != width || (std::max)(1u, source.Height >> sourceMip) != height ||
			(box && (box->left || box->top || box->front || box->right != width || box->bottom != height || box->back != 1)))
			return;
		DX12RecordFrameProducer(list, src.pResource, D3D12_RESOURCE_STATE_COPY_SOURCE, 0,
			src.SubresourceIndex, true, std::move(upload), "texture_copy");
		return;
	}
	if (src.Type != D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT)
		return;
	const auto &footprint = src.PlacedFootprint.Footprint;
	if (!rowBytes || rowBytes > footprint.RowPitch || footprint.Format != desc.Format || footprint.Depth != 1 ||
		(footprint.Width != width && (!blocks || footprint.Width != ((width + 3) & ~3u))) ||
		(footprint.Height != height && (!blocks || footprint.Height != ((height + 3) & ~3u))) ||
		(box && (box->left || box->top || box->front || box->right != footprint.Width ||
			box->bottom != footprint.Height || box->back != 1)))
		return;
	upload.sourceOffset = src.PlacedFootprint.Offset;
	upload.rowPitch = footprint.RowPitch;
	const UINT64 bytes = UINT64{rows - 1} * footprint.RowPitch + rowBytes;
	if (!SaveUpload(src.pResource, bytes, upload) && readbackAllowed)
		DX12RecordFrameProducer(list, src.pResource, D3D12_RESOURCE_STATE_COPY_SOURCE, bytes,
			0, false, std::move(upload), "texture_upload_copy");
}

static void CaptureResourceMapWrites(
	ID3D12Resource *resource, UINT subresource,
	const D3D12_RANGE *writtenRange, UINT64 resourceWidth, const void *caller)
{
	bool upload = false;
	const void *mapped = TakeResourceMap(resource, subresource, upload);
	if (!mapped)
		return;
	// A null range means the whole subresource may have changed. An empty
	// range explicitly means no CPU writes and must not update generations.
	if (writtenRange && writtenRange->End <= writtenRange->Begin)
		return;
	if (!CaptureAllowedForCaller(caller)) {
		// Never read driver-synchronized mappings from middleware; keep the
		// cache coherent by dropping the entry instead of serving stale data.
		DX12InvalidateBufferContent(resource);
		return;
	}
	UINT64 offset = 0;
	UINT64 bytes = 0;
	if (writtenRange) {
		offset = writtenRange->Begin;
		bytes = writtenRange->End - writtenRange->Begin;
	} else {
		bytes = resourceWidth;
	}
	if (!bytes || bytes > SIZE_MAX)
		return;
	// Size bound is only a memory sanity net for the content cache; the
	// deadlock guard is the caller-module allowlist above. Large game-side
	// buffers (upload arenas, big meshes) must still be capturable, so the
	// bound is deliberately loose. Oversized ranges are invalidated instead.
	constexpr UINT64 kMaxCaptureBytes = 256ull * 1024 * 1024;
	if (bytes > kMaxCaptureBytes || offset > kMaxCaptureBytes) {
		DX12InvalidateBufferContent(resource);
		return;
	}
	// CPU upload memory may be overwritten immediately after Unmap. Capture
	// the caller-owned written range while this mapping is still valid.
	if (!upload) {
		static volatile LONG captureSkipLogCounter = 0;
		if ((InterlockedIncrement(&captureSkipLogCounter) & 0xFF) == 1) {
			DX12_LOG("DX12BufferCaptureSkip",
				"stage=not_upload_or_untracked,resource=%p,offset=%llu,bytes=%llu",
				resource,
				static_cast<unsigned long long>(offset),
				static_cast<unsigned long long>(bytes));
		}
		return;
	}
	if (offset <= resourceWidth && bytes <= resourceWidth - offset) {
		const auto *data = static_cast<const uint8_t *>(mapped) + offset;
		const UINT64 captureSession = DX12FrameAnalysisState::CapturesUploads() ?
			DX12FrameAnalysisState::CapturingSessionFast() : 0;
		static thread_local std::vector<uint8_t> uploadScratch;
		std::vector<uint8_t> owned;
		auto &snapshot = captureSession || bytes > (1ull << 20) ? owned : uploadScratch;
		if (!DX12SnapshotMappedBytes(snapshot, data, static_cast<size_t>(bytes))) {
			DX12FrameAnalysisState::ForgetUploadSource(resource);
			DX12InvalidateBufferContentRange(resource, offset, bytes);
			return;
		}
		if (DX12Mcp::Tracing.load(std::memory_order_relaxed))
			DX12Mcp::Record(DX12Mcp::Operation::UploadSample, nullptr, resource,
				nullptr, offset, 0, bytes, subresource, 0, 0, snapshot.data());
		if ((!DX12FrameAnalysisState::IsCpuOnly() || DX12ResourceTrackingPolicyUtils::NeedsIaContentTracking() ||
				DX12HuntNeedsHotPath()) && !DX12CacheBufferContentRange(resource, offset, snapshot.data(), snapshot.size()))
			DX12InvalidateBufferContentRange(resource, offset, bytes);
		if (captureSession)
			DX12FrameAnalysisState::RememberUploadSource(captureSession, resource, offset, std::move(snapshot));
	}
}


// Wrapper-mode Map interception. ResourceWrapper::Map routes here so buffer
// content capture works without any code patching (RenderDoc-style).
HRESULT DX12ResourceTrackerHookRuntime::WrappedResourceMap(
	ID3D12Resource *resource, UINT subresource, const D3D12_RANGE *readRange, void **data)
{
	if (!resource)
		return E_POINTER;

	HRESULT hr = E_FAIL;
	{
		DX12_PROF_CREATE_SCOPE(ResourceMapHook, Original);
		hr = resource->Map(subresource, readRange, data);
	}
	{
		DX12_PROF_CREATE_SCOPE(ResourceMapHook, Record);
		if (SUCCEEDED(hr) && data && *data) {
			if (DX12FrameAnalysisState::CapturesUploads() && resource->GetDesc().Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
				RegisterCpuMappableResource(resource);
			TrackResourceMap(resource, subresource, *data);
		}
	}
	return hr;
}

// Wrapper-mode Unmap interception. ResourceWrapper::Unmap routes here.
void DX12ResourceTrackerHookRuntime::WrappedResourceUnmap(
	ID3D12Resource *resource, UINT subresource,
	const D3D12_RANGE *writtenRange, UINT64 resourceWidth, const void *caller)
{
	if (!resource)
		return;

	{
		DX12_PROF_CREATE_SCOPE(ResourceUnmapHook, Record);
		CaptureResourceMapWrites(resource, subresource, writtenRange, resourceWidth, caller);
	}

	{
		DX12_PROF_CREATE_SCOPE(ResourceUnmapHook, Original);
		resource->Unmap(subresource, writtenRange);
	}
}

// Resource VTable Hook Installation
void DX12ResourceTrackerHookRuntime::InstallMapUnmapHooks(ID3D12Resource *resource)
{
	if (!resource)
		return;

	// DX11 keeps CPU-side buffer content for region hashing; DX12 needs the same
	// data when IA texture overrides are active, not only during dump/hunt.
	if (!DX12ResourceTrackingPolicyUtils::NeedsDumpOrHuntingTracking() &&
	    !DX12ResourceTrackingPolicyUtils::NeedsIaContentTracking())
		return;

	D3D12_RESOURCE_DESC desc = resource->GetDesc();
	if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER)
		return;

	RegisterCpuMappableResource(resource);

	// Wrapper-only mode: ResourceWrapper::Map/Unmap perform the same capture via
	// DX12ResourceTrackerHookRuntime::WrappedResourceMap/WrappedResourceUnmap;
	// vtable patching was removed (DLSS FG compat).
}
