// DX12ResourceMapCapture: CPU-mappable registry and Map/Unmap write capture.
// Split from DX12ResourceTracking.cpp; implementation unit for its module.
#include "DX12Core.h"
#include "DX12Hooks.h"
#include "DX12Tracking.h"
#include "DX12Runtime.h"
#include "DX12Resources.h"
#include "DX12Presentation.h"
#include <algorithm>
#include <chrono>
#include <atomic>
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
		(heap.Type != D3D12_HEAP_TYPE_UPLOAD && heap.Type != D3D12_HEAP_TYPE_READBACK))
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
		if (DX12Mcp::Tracing.load(std::memory_order_relaxed))
			DX12Mcp::Record(DX12Mcp::Operation::UploadSample, nullptr, resource,
				nullptr, offset, 0, bytes, subresource, 0, 0, data);
		DX12CacheBufferContentRange(resource, offset, data, static_cast<size_t>(bytes));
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
