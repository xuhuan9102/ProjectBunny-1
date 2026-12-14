// DX12ShaderHunt: hunt state, stage/IA navigation and skip logic.
// Split from DX12ShaderTools.cpp; implementation unit for its module.
#include "DX12Core.h"
#include "IniHuntingMode.h"
#include <mutex>
#include "DX12Hooks.h"
#include "DX12Tracking.h"
#include "DX12Runtime.h"
#include "DX12Resources.h"
#include "DX12Presentation.h"

#include <Windows.h>
#include <Shlwapi.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <algorithm>
#include <compare>
#include <array>
#include <iterator>
#include <map>
#include <new>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>



struct StageSelection
{
	std::set<UINT64> visited;
	UINT64 selectedHash = 0;
	size_t selected = 0;
	bool armed = false;
};

struct IaVisit
{
	uint32_t viewHash = 0;
	UINT format = 0;
	UINT viewBytes = 0;
	UINT stride = 0;
	bool indirect = false;
	UINT64 lastSubmittedFrame = 0;
	UINT boundFirstIndex = 0;
	UINT64 indexDrawHash = 0;
};

struct IbRangeKey
{
	UINT64 allocation = 0;
	UINT64 allocationGeneration = 0;
	UINT64 indexByteOffset = 0;
	UINT format = 0;
	UINT indexCount = 0;
	INT baseVertex = 0;
	UINT firstInstance = 0;
	UINT instanceCount = 0;
	auto operator<=>(const IbRangeKey &) const = default;
};

struct IaHuntKey
{
	// Render passes and shader variants can submit the same IA geometry.
	// Only the buffer and draw arguments participate in range identity.
	uint32_t buffer = 0;
	UINT firstIndex = 0;
	UINT indexCount = 0;
	INT baseVertex = 0;
	UINT firstInstance = 0;
	UINT instanceCount = 0;
	UINT vertexSlot = 0;
	uint32_t indexBuffer = 0;
	bool indexed = false;
	auto operator<=>(const IaHuntKey &) const = default;
};

using IaRanges = std::map<IaHuntKey, IaVisit>;
using IbRanges = std::map<IbRangeKey, IaVisit>;

struct IbBrowseKey
{
	IbRangeKey range;
	UINT viewBytes = 0;
	bool relative = false;
	auto operator<=>(const IbBrowseKey &) const = default;
};

struct IbBrowseEntry
{
	IbRangeKey live;
	IaVisit liveVisit;
	uint32_t referenceHash = 0;
	UINT64 drawHash = 0;
	UINT64 batch = 0;
	bool moved = false;
};

struct IbBrowseSlot
{
	IbBrowseKey identity;
	IbRangeKey lastPhysical;
};

struct IbSelection
{
	IbRanges active;
	std::map<IbBrowseKey, IbBrowseEntry> browse;
	std::vector<IbBrowseSlot> ordered;
	size_t position = 0;
	std::optional<IbBrowseKey> liveCursor;
	IbRangeKey batchMatch;
};

struct IbViewFamily
{
	UINT64 offset = 0;
	size_t ranges = 0;
	bool distinctViews = false;
};

struct VbSelection
{
	std::map<uint32_t, IaRanges> active;
	IaHuntKey selected;
	bool rangeSelected = false;
};

struct HuntIaBuffer
{
	const char *role = "";
	D3D12_GPU_VIRTUAL_ADDRESS gpuVa = 0;
	UINT size = 0;
	UINT stride = 0;
	UINT slot = 0;
	UINT format = 0;
	bool valid = false;
};

struct HuntCommandListVisits
{
	std::set<UINT64> vs;
	std::set<UINT64> ps;
	std::set<UINT64> cs;
	IbRanges ib;
	IaRanges vb;
	bool hasIndexedDraw = false;
};

static SRWLOCK gHuntLock = SRWLOCK_INIT;
static std::atomic<unsigned> gHuntingMode{HUNTING_MODE_DISABLED};
static std::mutex gHuntingModeMutex;
static bool gHuntingKeysEnabled = true; // protected by gHuntingModeMutex
// Sharded per-list visit accumulators. DX11 assumed single-threaded
// recording, so one global map + one global lock worked; under DX12 every
// recording thread's every draw queued on the single gHuntLock. Visits are
// keyed by command list and each access targets exactly one list, so shard
// the map by list pointer: record paths only take their shard's lock,
// cutting cross-thread contention to same-shard collisions (1/64).
static constexpr size_t kHuntVisitsShardCount = 64;
struct HuntVisitsShard
{
	SRWLOCK lock = SRWLOCK_INIT;
	std::unordered_map<ID3D12GraphicsCommandList*, HuntCommandListVisits> entries;
};
static HuntVisitsShard gHuntVisitsShards[kHuntVisitsShardCount];

static HuntVisitsShard &HuntVisitsShardFor(ID3D12GraphicsCommandList *commandList)
{
	const UINT_PTR key = reinterpret_cast<UINT_PTR>(commandList);
	return gHuntVisitsShards[(key >> 4) % kHuntVisitsShardCount];
}

static StageSelection gVS;
static StageSelection gPS;
static StageSelection gCS;
static IbSelection gIB;
static IbRanges gPendingIbRanges;
static VbSelection gVB;
static std::atomic<HuntCopyTarget> gSearchTarget{HuntCopyTarget::None};
static int gPendingDirection = 0; // protected by gHuntLock
static bool gPendingIaRange = false;
static UINT64 gPresentFrames = 0;
static UINT64 gIndexedFrames = 0;
static bool gIndexedDrawSubmitted = false;
static constexpr int kDefaultVertexBufferLifetime = 6;
static int gIndexRangeLifetime = 0;
static int gVertexBufferLifetime = kDefaultVertexBufferLifetime;
static UINT64 gLastOverlayStatsFrame = 0;

static HuntIaBuffer MakeIaView(
	const char *role, UINT slot, UINT64 gpuVa, UINT size, UINT stride, UINT format)
{
	HuntIaBuffer buffer;
	buffer.role = role ? role : "";
	buffer.slot = slot;
	if (!gpuVa || !size)
		return buffer;

	buffer.gpuVa = gpuVa;
	buffer.size = size;
	buffer.stride = stride;
	buffer.format = format;
	buffer.valid = true;
	return buffer;
}
static UINT64 SelectedHashLocked(const StageSelection &stage)
{
	return stage.selectedHash;
}

static void AddVisitedLocked(StageSelection &stage, UINT64 hash)
{
	if (!hash)
		return;
	const bool inserted = stage.visited.insert(hash).second;
	if (inserted && stage.armed && hash < stage.selectedHash)
		++stage.selected;
	DX12_PROF_COUNT("Rm.HuntVisitedWrite");
}

static uint32_t IaSelectionHash(const HuntIaBuffer &buffer, uint32_t *viewHash = nullptr)
{
	DX12BufferResourceSummary summary;
	if (!buffer.valid || !DX12ResolveBufferResourceByGpuVa(buffer.gpuVa, buffer.size, &summary))
		return 0;
	// Match the underlying buffer layout across frame copies and ring views.
	// Physical resource identities rotate even when the Hunting hash agrees.
	const uint32_t selectionHash = DX12HashIaBufferContentView(summary.gpuVirtualAddress,
		buffer.size, buffer.stride, buffer.format, 0);
	if (viewHash && selectionHash) {
		// The UI and clipboard still need a hash that matches the actual view.
		*viewHash = summary.gpuVirtualAddress == buffer.gpuVa && buffer.slot == 0 ?
			selectionHash : DX12HashIaBufferContentView(
				buffer.gpuVa, buffer.size, buffer.stride, buffer.format, buffer.slot);
	}
	return selectionHash;
}

static UINT64 IndexRangeHash(const IbRangeKey &key)
{
	const std::array<UINT64, 8> fields{key.allocation, key.allocationGeneration, key.indexByteOffset, key.format, key.indexCount,
		static_cast<uint32_t>(key.baseVertex), key.firstInstance, key.instanceCount};
	return Fnv1a64(fields.data(), sizeof(fields));
}

static UINT64 VertexRangeHash(const IaHuntKey &key)
{
	const std::array<uint32_t, 9> fields{key.buffer, key.firstIndex, key.indexCount,
		static_cast<uint32_t>(key.baseVertex), key.firstInstance, key.instanceCount,
		key.vertexSlot, key.indexBuffer, key.indexed ? 1u : 0u};
	return Fnv1a64(fields.data(), sizeof(fields));
}

template <class Ranges>
static void ExpireRangesLocked(Ranges &ranges, UINT64 frame, int lifetime)
{
	const UINT64 retained = static_cast<UINT64>(lifetime) + 1;
	std::erase_if(ranges, [frame, retained](const auto &range) {
		return frame - range.second.lastSubmittedFrame > retained;
	});
}

static UINT64 IbViewOffset(const IbRangeKey &key, const IaVisit &visit)
{
	const UINT indexBytes = key.format == DXGI_FORMAT_R16_UINT ? 2 : 4;
	return key.indexByteOffset - static_cast<UINT64>(visit.boundFirstIndex) * indexBytes;
}

static bool SameIbAllocation(const IbRangeKey &a, const IbRangeKey &b)
{
	return a.allocation == b.allocation && a.allocationGeneration == b.allocationGeneration && a.format == b.format;
}

static bool SameIbViewRange(const IbRangeKey &key, UINT first, UINT bytes,
	const IbRangeKey &other, const IaVisit &visit)
{
	return SameIbAllocation(key, other) && first == visit.boundFirstIndex && bytes == visit.viewBytes &&
		key.indexCount == other.indexCount && key.baseVertex == other.baseVertex &&
		key.firstInstance == other.firstInstance && key.instanceCount == other.instanceCount;
}

static std::array<UINT64, 4> IbViewFamilyKey(const IbRangeKey &key, const IaVisit &visit)
{
	return {key.allocation, key.allocationGeneration, key.format, visit.viewBytes};
}

static void RefreshIbBrowseLocked()
{
	std::map<std::array<UINT64, 4>, IbViewFamily> families;
	for (const auto &[key, visit] : gIB.active) {
		auto &family = families[IbViewFamilyKey(key, visit)];
		const auto offset = IbViewOffset(key, visit);
		if (family.ranges++ == 0)
			family.offset = offset;
		else if (family.offset != offset)
			family.distinctViews = true;
	}

	for (const auto &[key, visit] : gIB.active) {
		const auto &family = families.find(IbViewFamilyKey(key, visit))->second;
		const bool relative = family.ranges > 1 && !family.distinctViews;
		IbBrowseKey browseKey{key, relative ? visit.viewBytes : 0, relative};
		if (relative)
			browseKey.range.indexByteOffset -= family.offset;
		const auto [found, inserted] = gIB.browse.try_emplace(browseKey);
		auto &entry = found->second;
		if (inserted) {
			entry.referenceHash = visit.viewHash;
			entry.drawHash = IndexRangeHash(key);
		} else if (entry.live != key) {
			entry.moved = true;
		}
		entry.live = key;
		entry.liveVisit = visit;
		entry.batch = gIndexedFrames;
	}
	std::erase_if(gIB.browse, [](const auto &row) { return row.second.batch != gIndexedFrames; });
}

static const IbBrowseEntry *SelectedIbBrowseLocked(const IbSelection &selection)
{
	if (!selection.liveCursor)
		return nullptr;
	const auto range = selection.browse.find(*selection.liveCursor);
	return range == selection.browse.end() ? nullptr : &range->second;
}

static void RefreshIbCursorLocked(IbSelection &selection)
{
	selection.liveCursor.reset();
	if (selection.ordered.empty())
		return;
	auto &slot = selection.ordered[selection.position];
	auto match = selection.browse.find(slot.identity);
	if (match == selection.browse.end()) {
		// A second view can change how the live list keys this allocation.
		// Recover the exact physical range without remapping the browse slots.
		const auto physical = selection.active.find(slot.lastPhysical);
		if (physical == selection.active.end())
			return;
		match = selection.browse.find({physical->first, 0, false});
		if (match == selection.browse.end()) {
			auto relative = physical->first;
			relative.indexByteOffset -= IbViewOffset(physical->first, physical->second);
			match = selection.browse.find({relative, physical->second.viewBytes, true});
			if (match == selection.browse.end() || match->second.live != physical->first)
				return;
		}
	}
	slot.lastPhysical = match->second.live;
	selection.liveCursor = match->first;
}

static void ExpireInactiveIaLocked(VbSelection &selection)
{
	for (auto group = selection.active.begin(); group != selection.active.end();) {
		ExpireRangesLocked(group->second, gPresentFrames, gVertexBufferLifetime);
		group = group->second.empty() ? selection.active.erase(group) : std::next(group);
	}
	if (!selection.selected.buffer)
		return;
	const auto group = selection.active.find(selection.selected.buffer);
	if (group == selection.active.end() ||
		(selection.rangeSelected && !group->second.contains(selection.selected))) {
		selection.selected = {};
		selection.rangeSelected = false;
	}
}

template <class Ranges, class Key>
static void PublishIaVisitLocked(Ranges &ranges, const Key &key, const IaVisit &visit, UINT64 frame)
{
	const auto item = ranges.try_emplace(key, visit).first;
	item->second.lastSubmittedFrame = frame;
	DX12_PROF_COUNT("Rm.HuntVisitedWrite");
}

static void StageIbVisitsLocked(const IbRanges &visits)
{
	for (const auto &[key, visit] : visits) {
		const auto previous = gIB.active.find(key);
		if (previous != gIB.active.end()) {
			auto &published = previous->second;
			if (published.lastSubmittedFrame == gIndexedFrames)
				continue;
			published.lastSubmittedFrame = gIndexedFrames;
			if (published.viewHash == visit.viewHash && published.boundFirstIndex == visit.boundFirstIndex &&
				published.viewBytes == visit.viewBytes && published.indirect == visit.indirect)
				continue;
		}
		const auto [entry, inserted] = gPendingIbRanges.try_emplace(key, visit);
		if (inserted) {
			entry->second.lastSubmittedFrame = gIndexedFrames;
			DX12_PROF_COUNT("Rm.HuntVisitedWrite");
		}
	}
}

static void PublishIbBatchLocked()
{
	// Readers see either side of this boundary, never the union of two submissions.
	gIB.active.merge(gPendingIbRanges);
	for (const auto &[key, visit] : gPendingIbRanges)
		gIB.active.find(key)->second = visit;
	gPendingIbRanges.clear();
	++gIndexedFrames;
	if (gIndexRangeLifetime >= 0)
		ExpireRangesLocked(gIB.active, gIndexedFrames, gIndexRangeLifetime);
	gIB.batchMatch = {};
	RefreshIbBrowseLocked();
	for (auto &slot : gIB.ordered) {
		if (!slot.identity.relative)
			continue;
		const auto live = gIB.browse.find(slot.identity);
		if (live != gIB.browse.end())
			slot.lastPhysical = live->second.live;
	}
	RefreshIbCursorLocked(gIB);
}

static void PublishIaVisitsLocked(VbSelection &selection, const IaRanges &visits)
{
	for (const auto &[key, visit] : visits)
		PublishIaVisitLocked(selection.active[key.buffer], key, visit, gPresentFrames);
}

static void SetSearchTargetLocked(HuntCopyTarget target)
{
	if (gSearchTarget.load(std::memory_order_relaxed) == target)
		return;
	gVS = StageSelection();
	gPS = StageSelection();
	gCS = StageSelection();
	gIB = {};
	gPendingIbRanges.clear();
	gVB = {};
	gPendingDirection = 0;
	gPendingIaRange = false;
	gIndexedDrawSubmitted = false;
	gSearchTarget.store(target, std::memory_order_release);
}

static size_t DisplayIndexLocked(const StageSelection &stage)
{
	return stage.armed && !stage.visited.empty() ? stage.selected + 1 : 0;
}

static size_t DisplayIndexLocked(const IbSelection &selection)
{
	return selection.ordered.empty() ? 0 : selection.position + 1;
}

static size_t DisplayIndexLocked(const VbSelection &selection)
{
	if (!selection.selected.buffer)
		return 0;
	return static_cast<size_t>(std::distance(selection.active.begin(),
		selection.active.find(selection.selected.buffer))) + 1;
}

static const IaVisit *SelectedIaVisitLocked(const IbSelection &selection)
{
	const auto *entry = SelectedIbBrowseLocked(selection);
	return entry ? &entry->liveVisit : nullptr;
}

static size_t DisplayIaCountLocked(const IbSelection &selection)
{
	return selection.ordered.empty() ? selection.browse.size() : selection.ordered.size();
}

static bool HasIaCandidatesLocked(const IbSelection &selection)
{
	return !selection.ordered.empty() || !selection.browse.empty();
}

static size_t DisplayIaCountLocked(const VbSelection &selection)
{
	return selection.active.size();
}

static bool HasIaCandidatesLocked(const VbSelection &selection)
{
	return !selection.active.empty();
}

static const IaVisit *SelectedIaVisitLocked(const VbSelection &selection)
{
	const auto group = selection.active.find(selection.selected.buffer);
	if (group == selection.active.end())
		return nullptr;
	const auto &ranges = group->second;
	return &(selection.rangeSelected ? ranges.find(selection.selected) : ranges.begin())->second;
}

template <class Selection>
static uint32_t SelectedIaHashLocked(const Selection &selection)
{
	const auto *visit = SelectedIaVisitLocked(selection);
	return visit ? visit->viewHash : 0;
}

static size_t DisplayRangeIndexLocked(const VbSelection &selection, const IaRanges &ranges)
{
	return static_cast<size_t>(std::distance(ranges.begin(), ranges.find(selection.selected))) + 1;
}

static void AdvanceStage(StageSelection &stage, HuntCopyTarget target, const char *stageName, int delta)
{
	if (!DX12HuntIsEnabled())
		return;

	size_t selected = 0;
	size_t count = 0;
	UINT64 hash = 0;
	AcquireSRWLockExclusive(&gHuntLock);
	if (!DX12HuntIsEnabled()) {
		ReleaseSRWLockExclusive(&gHuntLock);
		return;
	}
	SetSearchTargetLocked(target);
	if (!stage.visited.empty()) {
		const size_t size = stage.visited.size();
		auto current = stage.visited.find(stage.selectedHash);
		if (!stage.armed || current == stage.visited.end()) {
			stage.selected = delta < 0 ? size - 1 : 0;
			current = delta < 0 ? std::prev(stage.visited.end()) : stage.visited.begin();
		} else if (delta < 0) {
			stage.selected = (stage.selected + size - 1) % size;
			current = current == stage.visited.begin() ?
				std::prev(stage.visited.end()) : std::prev(current);
		} else {
			stage.selected = (stage.selected + 1) % size;
			if (++current == stage.visited.end())
				current = stage.visited.begin();
		}
		stage.selectedHash = *current;
		stage.armed = true;
		gPendingDirection = 0;
	} else {
		gPendingDirection = delta;
	}
	selected = DisplayIndexLocked(stage);
	count = stage.visited.size();
	hash = SelectedHashLocked(stage);
	ReleaseSRWLockExclusive(&gHuntLock);
	DX12_LOG("DX12HuntSelect",
		"target=%s,selected=%zu,count=%zu,hash=%016llx",
		stageName, selected, count, static_cast<unsigned long long>(hash));
}

template <class Map>
static auto StepHuntMap(const Map &items, typename Map::const_iterator current, int direction)
{
	if (direction < 0)
		return current == items.begin() ? std::prev(items.end()) : std::prev(current);
	if (current == items.end() || ++current == items.end())
		return items.begin();
	return current;
}

static void SelectIaLocked(IbSelection &selection, int direction, bool)
{
	if (selection.ordered.empty()) {
		selection.ordered.reserve(selection.browse.size());
		for (const auto &[key, entry] : selection.browse)
			selection.ordered.push_back({key, entry.live});
		selection.position = direction < 0 ? selection.ordered.size() - 1 : 0;
	} else if (direction < 0) {
		selection.position = selection.position ? selection.position - 1 : selection.ordered.size() - 1;
	} else {
		selection.position = (selection.position + 1) % selection.ordered.size();
	}
	RefreshIbCursorLocked(selection);
	selection.batchMatch = {};
	gPendingDirection = 0;
}

static void SelectIaLocked(VbSelection &selection, int direction, bool range)
{
	const auto &groups = selection.active;
	auto group = groups.find(selection.selected.buffer);
	if (!range || group == groups.end())
		group = StepHuntMap(groups, group, direction);
	if (range) {
		const auto &ranges = group->second;
		const auto current = selection.rangeSelected ? ranges.find(selection.selected) : ranges.end();
		selection.selected = StepHuntMap(ranges, current, direction)->first;
	} else {
		selection.selected = {group->first};
	}
	selection.rangeSelected = range;
	gPendingDirection = 0;
}

template <class Selection>
static void AdvanceIa(Selection &selection, HuntCopyTarget target, const char *stageName, int delta, bool range = false)
{
	if (!DX12HuntIsEnabled())
		return;

	size_t selected = 0;
	size_t count = 0;
	uint32_t hash = 0;
	AcquireSRWLockExclusive(&gHuntLock);
	if (!DX12HuntIsEnabled()) {
		ReleaseSRWLockExclusive(&gHuntLock);
		return;
	}
	SetSearchTargetLocked(target);
	if (HasIaCandidatesLocked(selection)) {
		SelectIaLocked(selection, delta, range);
	} else {
		gPendingDirection = delta;
		gPendingIaRange = range;
	}
	selected = DisplayIndexLocked(selection);
	count = DisplayIaCountLocked(selection);
	hash = SelectedIaHashLocked(selection);
	ReleaseSRWLockExclusive(&gHuntLock);
	DX12_LOG("DX12HuntSelect",
		"target=%s,selected=%zu,count=%zu,hash=%08x",
		stageName, selected, count, hash);
}

static HuntIaBuffer HuntIndexView(const DX12ActiveIaState &ia)
{
	if (!ia.hasIndexBuffer)
		return {};
	const auto &view = ia.indexBuffer;
	return MakeIaView("IB", 0, view.BufferLocation, view.SizeInBytes, 0,
		static_cast<UINT>(view.Format));
}

static IbRangeKey MakeIbRangeKey(const HuntIaBuffer &view, UINT firstIndex, UINT indexCount,
	INT baseVertex, UINT firstInstance, UINT instanceCount)
{
	DX12BufferResourceSummary resource;
	if (!view.valid || (view.format != DXGI_FORMAT_R16_UINT && view.format != DXGI_FORMAT_R32_UINT) ||
		!DX12ResolveBufferResourceByGpuVa(view.gpuVa, view.size, &resource))
		return {};
	const UINT indexBytes = view.format == DXGI_FORMAT_R16_UINT ? 2 : 4;
	// Different views can bind the same bytes. Normalize StartIndexLocation to the allocation.
	return {resource.gpuVirtualAddress, resource.resourceGeneration,
		resource.resourceOffset + static_cast<UINT64>(firstIndex) * indexBytes, view.format,
		indexCount, baseVertex, firstInstance, instanceCount};
}

DX12CapturedIbIdentity DX12HuntCaptureIbIdentity(const D3D12_INDEX_BUFFER_VIEW &view,
	const D3D12_DRAW_INDEXED_ARGUMENTS &draw)
{
	const auto ia = MakeIaView("IB", 0, view.BufferLocation, view.SizeInBytes, 0, view.Format);
	const auto key = MakeIbRangeKey(ia, draw.StartIndexLocation, draw.IndexCountPerInstance,
		draw.BaseVertexLocation, draw.StartInstanceLocation, draw.InstanceCount);
	if (!key.allocation)
		return {};
	DX12CapturedIbIdentity result{IndexRangeHash(key), 0};
	AcquireSRWLockShared(&gHuntLock);
	auto entry = gIB.browse.find({key, 0, false});
	if (entry == gIB.browse.end()) {
		auto relative = key;
		relative.indexByteOffset = UINT64{draw.StartIndexLocation} * (view.Format == DXGI_FORMAT_R16_UINT ? 2 : 4);
		entry = gIB.browse.find({relative, view.SizeInBytes, true});
	}
	if (entry != gIB.browse.end())
		result = {entry->second.drawHash, entry->second.referenceHash};
	ReleaseSRWLockShared(&gHuntLock);
	return result;
}

static HuntIaBuffer HuntVertexView(const DX12ActiveIaState &ia, UINT slot)
{
	if (!ia.hasVertexBuffer[slot])
		return {};
	const auto &view = ia.vertexBuffers[slot];
	return MakeIaView("VB", slot, view.BufferLocation, view.SizeInBytes, view.StrideInBytes, 0);
}

static bool CanContributeColor(const DX12SimulateContext &state)
{
	if (!DX12PipelineMayDrawColor(state.pipelineState))
		return false;
	if (!state.scissorRectCount)
		return true;
	return std::any_of(state.scissorRects, state.scissorRects + state.scissorRectCount,
		[](const D3D12_RECT &rect) { return rect.left < rect.right && rect.top < rect.bottom; });
}


static bool PsoShouldSkip(ID3D12PipelineState *pipelineState, bool dispatch, UINT64 vs, UINT64 ps, UINT64 cs)
{
	DX12PsoShaderInfo info = {};
	if (!pipelineState || !DX12GetPipelineStateShaderInfo(pipelineState, &info))
		return false;

	if (dispatch)
		return cs && info.hasCS && info.cs == cs;

	return (vs && info.hasVS && info.vs == vs) ||
		(ps && info.hasPS && info.ps == ps);
}

void DX12HuntResetCommandList(ID3D12GraphicsCommandList *commandList, ID3D12PipelineState *pipelineState)
{
	if (!DX12HuntIsEnabled() || !commandList)
		return;

	(void)pipelineState;
	HuntVisitsShard &shard = HuntVisitsShardFor(commandList);
	AcquireSRWLockExclusive(&shard.lock);
	if (!DX12HuntIsEnabled()) {
		ReleaseSRWLockExclusive(&shard.lock);
		return;
	}
	shard.entries.erase(commandList);
	ReleaseSRWLockExclusive(&shard.lock);
}

void DX12HuntUnregisterCommandList(ID3D12GraphicsCommandList *commandList)
{
	if (!commandList)
		return;

	bool removed = false;
	HuntVisitsShard &shard = HuntVisitsShardFor(commandList);
	AcquireSRWLockExclusive(&shard.lock);
	auto it = shard.entries.find(commandList);
	if (it != shard.entries.end()) {
		shard.entries.erase(it);
		removed = true;
	}
	ReleaseSRWLockExclusive(&shard.lock);

	if (removed) {
		DX12_LOG("DX12ShaderHunt",
			"stage=unregister_command_list,commandList=%p",
			commandList);
	}
}

void DX12HuntObservePipelineState(ID3D12PipelineState *pipelineState)
{
	const auto target = gSearchTarget.load(std::memory_order_acquire);
	if (!DX12HuntIsEnabled() ||
		(target != HuntCopyTarget::VS && target != HuntCopyTarget::PS && target != HuntCopyTarget::CS))
		return;
	DX12PsoShaderInfo info = {};
	if (!pipelineState || !DX12GetPipelineStateShaderInfo(pipelineState, &info))
		return;
	AcquireSRWLockExclusive(&gHuntLock);
	if (DX12HuntIsEnabled() && gSearchTarget.load(std::memory_order_relaxed) == target) {
		if (target == HuntCopyTarget::VS)
			AddVisitedLocked(gVS, info.hasVS ? info.vs : 0);
		else if (target == HuntCopyTarget::PS)
			AddVisitedLocked(gPS, info.hasPS ? info.ps : 0);
		else
			AddVisitedLocked(gCS, info.hasCS ? info.cs : 0);
	}
	ReleaseSRWLockExclusive(&gHuntLock);
}

void DX12HuntRecordDraw(
	ID3D12GraphicsCommandList *commandList, bool indexed,
	UINT vertexCount, UINT indexCount, UINT firstVertex, UINT firstIndex,
	INT baseVertex, UINT firstInstance, UINT instanceCount, bool indirect)
{
	const auto target = gSearchTarget.load(std::memory_order_acquire);
	if (!DX12HuntIsEnabled() || !commandList ||
		target == HuntCopyTarget::None || target == HuntCopyTarget::CS ||
		(target == HuntCopyTarget::IB && !indexed))
		return;

	const DX12SimulateContext *runtimeState =
		DX12CommandListRuntime::GetStatePtrFast(commandList);
	if (!runtimeState)
		return;

	UINT64 shaderHash = 0;
	IbRangeKey ibSelection;
	IaVisit ibVisit;
	std::array<std::pair<IaHuntKey, IaVisit>, ARRAYSIZE(runtimeState->ia.vertexBuffers)> vbHashes;
	UINT vbCount = 0;
	if (target == HuntCopyTarget::IB) {
		if (!indexCount || !instanceCount)
			return;
		if (CanContributeColor(*runtimeState)) {
			const auto view = HuntIndexView(runtimeState->ia);
			ibSelection = MakeIbRangeKey(view, firstIndex, indexCount, baseVertex, firstInstance, instanceCount);
			if (ibSelection.allocation) {
				ibVisit.viewHash = DX12HashIaBufferContentView(view.gpuVa, view.size, 0, view.format, 0);
				ibVisit.format = view.format;
				ibVisit.viewBytes = view.size;
				ibVisit.indirect = indirect;
				ibVisit.boundFirstIndex = firstIndex;
			}
		}
	} else if (target == HuntCopyTarget::VB) {
		if (!(indexed ? indexCount : vertexCount) || !instanceCount || !CanContributeColor(*runtimeState))
			return;
		const auto indexView = HuntIndexView(runtimeState->ia);
		const uint32_t index = indexed ? IaSelectionHash(indexView) : 0;
		const auto indexRange = indexed ? MakeIbRangeKey(indexView, firstIndex, indexCount,
			baseVertex, firstInstance, instanceCount) : IbRangeKey{};
		const UINT64 indexDrawHash = indexRange.allocation ? IndexRangeHash(indexRange) : 0;
		for (UINT slot = 0; slot < ARRAYSIZE(runtimeState->ia.vertexBuffers); ++slot) {
			if (!runtimeState->ia.hasVertexBuffer[slot])
				continue;
			IaVisit visit;
			const auto view = HuntVertexView(runtimeState->ia, slot);
			visit.viewBytes = view.size;
			visit.stride = view.stride;
			visit.indirect = indirect;
			visit.indexDrawHash = indexDrawHash;
			const uint32_t selection = IaSelectionHash(view, &visit.viewHash);
			if (visit.viewHash) {
				const IaHuntKey key{selection, indexed ? firstIndex : firstVertex, indexed ? indexCount : vertexCount,
					baseVertex, firstInstance, instanceCount, slot, index, indexed};
				vbHashes[vbCount++] = {key, visit};
			}
		}
	} else {
		DX12PsoShaderInfo info = {};
		if (runtimeState->pipelineState && DX12GetPipelineStateShaderInfo(runtimeState->pipelineState, &info))
			shaderHash = target == HuntCopyTarget::VS ? (info.hasVS ? info.vs : 0) : (info.hasPS ? info.ps : 0);
	}
	if (!shaderHash && target != HuntCopyTarget::IB && !vbCount)
		return;

	HuntVisitsShard &shard = HuntVisitsShardFor(commandList);
	AcquireSRWLockExclusive(&shard.lock);
	if (DX12HuntIsEnabled() && gSearchTarget.load(std::memory_order_acquire) == target) {
		HuntCommandListVisits &visits = shard.entries[commandList];
		if (target == HuntCopyTarget::IB)
			visits.hasIndexedDraw = true;
		if (shaderHash)
			(target == HuntCopyTarget::VS ? visits.vs : visits.ps).insert(shaderHash);
		if (ibSelection.allocation)
			visits.ib.try_emplace(ibSelection, ibVisit);
		for (UINT i = 0; i < vbCount; ++i) {
			const auto &[selection, hash] = vbHashes[i];
			visits.vb.try_emplace(selection, hash);
		}
	}
	ReleaseSRWLockExclusive(&shard.lock);
}

bool DX12HuntIsSearchingDrawRanges()
{
	const auto target = gSearchTarget.load(std::memory_order_relaxed);
	return DX12HuntIsEnabled() && (target == HuntCopyTarget::IB || target == HuntCopyTarget::VB);
}

void DX12HuntPublishCommandList(ID3D12GraphicsCommandList *commandList)
{
	const auto target = gSearchTarget.load(std::memory_order_acquire);
	if (!DX12HuntIsEnabled() || !commandList || target == HuntCopyTarget::None)
		return;

	// Read this list's accumulated visits under its shard lock, then merge
	// into the global selections under gHuntLock. The two locks are never
	// held together (shard first, release, then global), so there is no
	// lock-order inversion against the record paths or the toggle clear.
	HuntCommandListVisits visits;
	HuntVisitsShard &shard = HuntVisitsShardFor(commandList);
	AcquireSRWLockShared(&shard.lock);
	auto it = shard.entries.find(commandList);
	if (it != shard.entries.end())
		visits = it->second;
	ReleaseSRWLockShared(&shard.lock);
	AcquireSRWLockExclusive(&gHuntLock);
	if (DX12HuntIsEnabled() && gSearchTarget.load(std::memory_order_relaxed) == target) {
		switch (target) {
		case HuntCopyTarget::VS:
			for (UINT64 hash : visits.vs) AddVisitedLocked(gVS, hash);
			break;
		case HuntCopyTarget::PS:
			for (UINT64 hash : visits.ps) AddVisitedLocked(gPS, hash);
			break;
		case HuntCopyTarget::CS:
			for (UINT64 hash : visits.cs) AddVisitedLocked(gCS, hash);
			break;
		case HuntCopyTarget::IB:
			gIndexedDrawSubmitted |= visits.hasIndexedDraw;
			StageIbVisitsLocked(visits.ib);
			break;
		case HuntCopyTarget::VB: PublishIaVisitsLocked(gVB, visits.vb); break;
		default: break;
		}
	}
	ReleaseSRWLockExclusive(&gHuntLock);
}

void DX12HuntRecordDispatch(ID3D12GraphicsCommandList *commandList)
{
	if (!DX12HuntIsEnabled() || !commandList ||
		gSearchTarget.load(std::memory_order_acquire) != HuntCopyTarget::CS)
		return;

	const DX12SimulateContext *runtimeState =
		DX12CommandListRuntime::GetStatePtrFast(commandList);
	ID3D12PipelineState *pipelineState = runtimeState ? runtimeState->pipelineState : nullptr;
	DX12PsoShaderInfo info = {};
	const bool hasInfo = pipelineState &&
		DX12GetPipelineStateShaderInfo(pipelineState, &info);

	HuntVisitsShard &shard = HuntVisitsShardFor(commandList);
	AcquireSRWLockExclusive(&shard.lock);
	if (DX12HuntIsEnabled() && gSearchTarget.load(std::memory_order_acquire) == HuntCopyTarget::CS) {
		HuntCommandListVisits &visits = shard.entries[commandList];
		if (hasInfo && info.hasCS)
			visits.cs.insert(info.cs);
	}
	ReleaseSRWLockExclusive(&shard.lock);
}

bool DX12HuntShouldSkipDraw(
	ID3D12GraphicsCommandList *commandList, bool indexed,
	UINT vertexCount, UINT indexCount, UINT firstVertex, UINT firstIndex,
	INT baseVertex, UINT firstInstance, UINT instanceCount)
{
	const auto target = gSearchTarget.load(std::memory_order_acquire);
	if (!commandList || !DX12HuntIsEnabled() || target == HuntCopyTarget::None ||
		target == HuntCopyTarget::CS || (target == HuntCopyTarget::IB && !indexed))
		return false;

	UINT64 selected = 0;
	IbRangeKey selectedIb;
	IbBrowseKey browseIb;
	IaVisit browseVisit;
	bool followsIbView = false;
	IaHuntKey selectedIa;
	bool rangeSelected = false;
	AcquireSRWLockShared(&gHuntLock);
	if (DX12HuntIsEnabled() && gSearchTarget.load(std::memory_order_relaxed) == target) {
		switch (target) {
		case HuntCopyTarget::VS: selected = gVS.armed ? SelectedHashLocked(gVS) : 0; break;
		case HuntCopyTarget::PS: selected = gPS.armed ? SelectedHashLocked(gPS) : 0; break;
		case HuntCopyTarget::IB:
			if (const auto *entry = SelectedIbBrowseLocked(gIB)) {
				selectedIb = entry->live;
				browseIb = *gIB.liveCursor;
				followsIbView = browseIb.relative && entry->moved;
				browseVisit = entry->liveVisit;
			}
			break;
		case HuntCopyTarget::VB: selectedIa = gVB.selected; rangeSelected = gVB.rangeSelected; break;
		default: break;
		}
	}
	ReleaseSRWLockShared(&gHuntLock);
	if (!selected && !selectedIb.allocation && !selectedIa.buffer)
		return false;

	const DX12SimulateContext *runtimeState =
		DX12CommandListRuntime::GetStatePtrFast(commandList);
	if (!runtimeState)
		return false;
	if (target == HuntCopyTarget::IB) {
		const auto view = HuntIndexView(runtimeState->ia);
		const auto range = MakeIbRangeKey(view, firstIndex, indexCount, baseVertex, firstInstance, instanceCount);
		if (!followsIbView)
			return range == selectedIb;
		const bool matches = range == selectedIb || SameIbViewRange(range, firstIndex, view.size, browseIb.range, browseVisit);
		if (!matches)
			return false;
		AcquireSRWLockExclusive(&gHuntLock);
		bool skip = false;
		if (DX12HuntIsEnabled() && gSearchTarget.load(std::memory_order_relaxed) == target &&
			gIB.liveCursor == browseIb) {
			// A streaming view may move again before the next Present. Claim at
			// most one exact range for this selection during a submission batch.
			if (!gIB.batchMatch.allocation)
				gIB.batchMatch = range;
			skip = gIB.batchMatch == range;
		}
		ReleaseSRWLockExclusive(&gHuntLock);
		return skip;
	}
	if (target == HuntCopyTarget::VB) {
		if (!rangeSelected) {
			for (UINT slot = 0; slot < ARRAYSIZE(runtimeState->ia.vertexBuffers); ++slot) {
				if (runtimeState->ia.hasVertexBuffer[slot] &&
					IaSelectionHash(HuntVertexView(runtimeState->ia, slot)) == selectedIa.buffer)
					return true;
			}
			return false;
		}
		const UINT slot = selectedIa.vertexSlot;
		if (slot >= ARRAYSIZE(runtimeState->ia.vertexBuffers) || !runtimeState->ia.hasVertexBuffer[slot])
			return false;
		const uint32_t index = indexed ? IaSelectionHash(HuntIndexView(runtimeState->ia)) : 0;
		return selectedIa == IaHuntKey{IaSelectionHash(HuntVertexView(runtimeState->ia, slot)),
			indexed ? firstIndex : firstVertex, indexed ? indexCount : vertexCount,
			baseVertex, firstInstance, instanceCount, slot, index, indexed};
	}
	return PsoShouldSkip(runtimeState->pipelineState, false,
		target == HuntCopyTarget::VS ? selected : 0,
		target == HuntCopyTarget::PS ? selected : 0, 0);
}

bool DX12HuntShouldSkipDispatch(ID3D12GraphicsCommandList *commandList)
{
	if (!commandList || !DX12HuntIsEnabled() ||
		gSearchTarget.load(std::memory_order_acquire) != HuntCopyTarget::CS)
		return false;
	UINT64 selectedCS = 0;
	AcquireSRWLockShared(&gHuntLock);
	if (DX12HuntIsEnabled() && gCS.armed &&
		gSearchTarget.load(std::memory_order_relaxed) == HuntCopyTarget::CS)
		selectedCS = SelectedHashLocked(gCS);
	ReleaseSRWLockShared(&gHuntLock);
	if (!selectedCS)
		return false;
	const DX12SimulateContext *runtimeState =
		DX12CommandListRuntime::GetStatePtrFast(commandList);
	return runtimeState && PsoShouldSkip(runtimeState->pipelineState, true, 0, 0, selectedCS);
}

unsigned DX12HuntGetMode()
{
	return gHuntingMode.load(std::memory_order_acquire);
}

bool DX12HuntIsEnabled()
{
	return DX12HuntGetMode() == HUNTING_MODE_ENABLED;
}

bool DX12HuntNeedsHotPath()
{
	return DX12HuntIsEnabled();
}

static void SetHuntingModeLocked(unsigned next)
{
	const bool enabled = next == HUNTING_MODE_ENABLED;
	if (enabled == DX12HuntIsEnabled()) {
		gHuntingMode.store(next, std::memory_order_release);
		return;
	}
	size_t oldIa = 0;
	size_t oldIB = 0;
	size_t oldVB = 0;

	if (enabled) {
		for (HuntVisitsShard &visitsShard : gHuntVisitsShards) {
			AcquireSRWLockExclusive(&visitsShard.lock);
			oldIa += visitsShard.entries.size();
			visitsShard.entries.clear();
			ReleaseSRWLockExclusive(&visitsShard.lock);
		}
		AcquireSRWLockExclusive(&gHuntLock);
		oldIB = gIB.active.size();
		oldVB = gVB.active.size();
		gVS = StageSelection();
		gPS = StageSelection();
		gCS = StageSelection();
		gIB = {};
		gPendingIbRanges.clear();
		gVB = {};
		gPendingDirection = 0;
		gPendingIaRange = false;
		gIndexedDrawSubmitted = false;
		gSearchTarget.store(HuntCopyTarget::None, std::memory_order_release);
		gLastOverlayStatsFrame = gPresentFrames;
		ReleaseSRWLockExclusive(&gHuntLock);
		gHuntingMode.store(next, std::memory_order_release);
		DX12RuntimeState::SetRuntimeMode(DX12RuntimeMode::Hunting);
	} else {
		gHuntingMode.store(next, std::memory_order_release);
		DX12RuntimeState::SetRuntimeMode(DX12RuntimeMode::Mod);
	}

	DX12_LOG("DX12HuntToggle",
		"stage=state,enabled=%s,oldIa=%zu,oldIb=%zu,oldVb=%zu",
		enabled ? "true" : "false", oldIa, oldIB, oldVB);
	DX12HotPathState::Update();
	DX12_LOG("DX12HuntToggle",
		"stage=hotpath_update,enabled=%s",
		enabled ? "true" : "false");
	if (enabled) {
		DX12CommandListRuntime::BumpTrackingGeneration();
		DX12_LOG("DX12HuntToggle", "stage=bump_generation,enabled=true");
	}
	DX12_LOG_TEXT("DX12 hunting toggled %s\n", enabled ? "on" : "off");
}

void DX12HuntToggle()
{
	std::lock_guard lock(gHuntingModeMutex);
	if (gHuntingKeysEnabled)
		SetHuntingModeLocked(migoto::ToggledHuntingMode(DX12HuntGetMode()));
}

void DX12HuntApplyConfiguration(std::optional<unsigned> configured, std::optional<int> bufferHashLifetime)
{
	std::lock_guard lock(gHuntingModeMutex);
	AcquireSRWLockExclusive(&gHuntLock);
	gIndexRangeLifetime = bufferHashLifetime.value_or(0);
	gVertexBufferLifetime = bufferHashLifetime.value_or(kDefaultVertexBufferLifetime);
	ReleaseSRWLockExclusive(&gHuntLock);
	gHuntingKeysEnabled = !configured || *configured != HUNTING_MODE_DISABLED;
	SetHuntingModeLocked(migoto::LoadedHuntingMode(configured.value_or(DX12HuntGetMode())));
}


static void FinishPendingHuntSelection(StageSelection &stage)
{
	if (stage.visited.empty())
		return;
	stage.selected = gPendingDirection < 0 ? stage.visited.size() - 1 : 0;
	stage.selectedHash = gPendingDirection < 0 ? *stage.visited.rbegin() : *stage.visited.begin();
	stage.armed = true;
	gPendingDirection = 0;
}

template <class Selection>
static void FinishPendingHuntSelection(Selection &selection)
{
	if (HasIaCandidatesLocked(selection))
		SelectIaLocked(selection, gPendingDirection, gPendingIaRange);
}

void DX12HuntOnPresent()
{
	if (!DX12HuntIsEnabled()) {
		return;
	}

	size_t ibCount = 0;
	size_t vbCount = 0;
	bool shouldLog = false;
	AcquireSRWLockExclusive(&gHuntLock);
	gPresentFrames++;
	// Generated or duplicate Presents without indexed submissions keep the last list.
	if (std::exchange(gIndexedDrawSubmitted, false))
		PublishIbBatchLocked();
	if (gVertexBufferLifetime >= 0)
		ExpireInactiveIaLocked(gVB);
	if (gPendingDirection) {
		switch (gSearchTarget.load(std::memory_order_relaxed)) {
		case HuntCopyTarget::VS: FinishPendingHuntSelection(gVS); break;
		case HuntCopyTarget::PS: FinishPendingHuntSelection(gPS); break;
		case HuntCopyTarget::CS: FinishPendingHuntSelection(gCS); break;
		case HuntCopyTarget::IB: FinishPendingHuntSelection(gIB); break;
		case HuntCopyTarget::VB: FinishPendingHuntSelection(gVB); break;
		default: break;
		}
	}
	ibCount = gIB.active.size();
	vbCount = gVB.active.size();
	if (gPresentFrames - gLastOverlayStatsFrame >= 120) {
		gLastOverlayStatsFrame = gPresentFrames;
		shouldLog = true;
	}
	ReleaseSRWLockExclusive(&gHuntLock);

	if (shouldLog)
		DX12_LOG("DX12HuntIaStats",
			"frame=%llu,ib=%zu,vb=%zu",
			static_cast<unsigned long long>(gPresentFrames), ibCount, vbCount);
}

void DX12HuntPreviousVS() { AdvanceStage(gVS, HuntCopyTarget::VS, "VS", -1); }
void DX12HuntNextVS() { AdvanceStage(gVS, HuntCopyTarget::VS, "VS", 1); }
void DX12HuntPreviousPS() { AdvanceStage(gPS, HuntCopyTarget::PS, "PS", -1); }
void DX12HuntNextPS() { AdvanceStage(gPS, HuntCopyTarget::PS, "PS", 1); }
void DX12HuntPreviousCS() { AdvanceStage(gCS, HuntCopyTarget::CS, "CS", -1); }
void DX12HuntNextCS() { AdvanceStage(gCS, HuntCopyTarget::CS, "CS", 1); }
void DX12HuntPreviousIB() { AdvanceIa(gIB, HuntCopyTarget::IB, "IB", -1); }
void DX12HuntNextIB() { AdvanceIa(gIB, HuntCopyTarget::IB, "IB", 1); }
void DX12HuntPreviousVB() { AdvanceIa(gVB, HuntCopyTarget::VB, "VB", -1); }
void DX12HuntNextVB() { AdvanceIa(gVB, HuntCopyTarget::VB, "VB", 1); }
void DX12HuntPreviousIBRange() { DX12HuntPreviousIB(); }
void DX12HuntNextIBRange() { DX12HuntNextIB(); }
void DX12HuntPreviousVBRange() { AdvanceIa(gVB, HuntCopyTarget::VB, "VB", -1, true); }
void DX12HuntNextVBRange() { AdvanceIa(gVB, HuntCopyTarget::VB, "VB", 1, true); }

static bool CopyWideTextToClipboard(const wchar_t *text)
{
	if (!text || !text[0])
		return false;
	if (!OpenClipboard(nullptr))
		return false;
	EmptyClipboard();
	const size_t bytes = (wcslen(text) + 1) * sizeof(wchar_t);
	HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, bytes);
	if (!memory) {
		CloseClipboard();
		return false;
	}
	void *locked = GlobalLock(memory);
	if (!locked) {
		GlobalFree(memory);
		CloseClipboard();
		return false;
	}
	memcpy(locked, text, bytes);
	GlobalUnlock(memory);
	if (!SetClipboardData(CF_UNICODETEXT, memory)) {
		GlobalFree(memory);
		CloseClipboard();
		return false;
	}
	CloseClipboard();
	return true;
}

static const wchar_t *CopyTargetName(HuntCopyTarget target)
{
	switch (target) {
	case HuntCopyTarget::VS:
		return L"VS";
	case HuntCopyTarget::PS:
		return L"PS";
	case HuntCopyTarget::CS:
		return L"CS";
	case HuntCopyTarget::IB:
		return L"IB";
	case HuntCopyTarget::VB:
		return L"VB";
	default:
		return L"";
	}
}

void DX12HuntCopySelectedHash(HuntCopyTarget target)
{
	if (!DX12HuntIsEnabled())
		return;

	wchar_t text[32] = {};

	AcquireSRWLockShared(&gHuntLock);
	switch (target) {
	case HuntCopyTarget::VS:
		if (gVS.armed)
			swprintf_s(text, L"%016llx",
				static_cast<unsigned long long>(SelectedHashLocked(gVS)));
		break;
	case HuntCopyTarget::PS:
		if (gPS.armed)
			swprintf_s(text, L"%016llx",
				static_cast<unsigned long long>(SelectedHashLocked(gPS)));
		break;
	case HuntCopyTarget::CS:
		if (gCS.armed)
			swprintf_s(text, L"%016llx",
				static_cast<unsigned long long>(SelectedHashLocked(gCS)));
		break;
	case HuntCopyTarget::IB:
		if (SelectedIbBrowseLocked(gIB))
			swprintf_s(text, L"%08x", SelectedIaHashLocked(gIB));
		break;
	case HuntCopyTarget::VB:
		if (gVB.selected.buffer)
			swprintf_s(text, L"%08x", SelectedIaHashLocked(gVB));
		break;
	default:
		break;
	}
	ReleaseSRWLockShared(&gHuntLock);

	if (!text[0] || wcspbrk(text, L"123456789abcdefABCDEF") == nullptr) {
		DX12OverlayStatusState::SetWarning(L"DX12 hunting: no selected hash to copy");
		return;
	}

	wchar_t status[128];
	if (CopyWideTextToClipboard(text))
		swprintf_s(status, L"Copied %ls hash %ls", CopyTargetName(target), text);
	else
		swprintf_s(status, L"Copy %ls hash failed", CopyTargetName(target));
	DX12OverlayStatusState::SetStatus(status);
}

void DX12HuntResetSelection()
{
	if (!DX12HuntIsEnabled())
		return;

	AcquireSRWLockExclusive(&gHuntLock);
	SetSearchTargetLocked(HuntCopyTarget::None);
	ReleaseSRWLockExclusive(&gHuntLock);

	DX12OverlayStatusState::SetStatus(L"DX12 hunting selection reset");
}

void DX12HuntComposeOverlayText(wchar_t *buffer, size_t bufferCount)
{
	if (!buffer || !bufferCount)
		return;
	buffer[0] = 0;
	if (!DX12HuntIsEnabled())
		return;

	AcquireSRWLockShared(&gHuntLock);
	const UINT64 vs = SelectedHashLocked(gVS);
	const UINT64 ps = SelectedHashLocked(gPS);
	const UINT64 cs = SelectedHashLocked(gCS);
	const uint32_t vb = SelectedIaHashLocked(gVB);

	// The IB count and position describe the current browse pass.
	size_t offset = 0;
	offset += swprintf_s(buffer + offset, bufferCount - offset,
		L"VS:%zu/%zu  PS:%zu/%zu  CS:%zu/%zu  IB:%zu/%zu  VB:%zu/%zu",
		DisplayIndexLocked(gVS), gVS.visited.size(),
		DisplayIndexLocked(gPS), gPS.visited.size(),
		DisplayIndexLocked(gCS), gCS.visited.size(),
		DisplayIndexLocked(gIB), DisplayIaCountLocked(gIB),
		DisplayIndexLocked(gVB), gVB.active.size());

	// Line 2: the armed selections with their hashes (DX11 info lines).
	const auto *ib = SelectedIbBrowseLocked(gIB);
	bool anyArmed = gVS.armed || gPS.armed || gCS.armed || !gIB.ordered.empty() || gVB.selected.buffer;
	if (anyArmed) {
		offset += swprintf_s(buffer + offset, bufferCount - offset, L"\n");
		bool first = true;
		if (gVS.armed) {
			offset += swprintf_s(buffer + offset, bufferCount - offset,
				L"VS %016llx", static_cast<unsigned long long>(vs));
			first = false;
		}
		if (gPS.armed) {
			offset += swprintf_s(buffer + offset, bufferCount - offset,
				L"%lsPS %016llx", first ? L"" : L"   ",
				static_cast<unsigned long long>(ps));
			first = false;
		}
		if (gCS.armed) {
			offset += swprintf_s(buffer + offset, bufferCount - offset,
				L"%lsCS %016llx", first ? L"" : L"   ",
				static_cast<unsigned long long>(cs));
			first = false;
		}
		if (ib) {
			const auto &browse = *gIB.liveCursor;
			const auto &key = ib->live;
			const auto &visit = ib->liveVisit;
			offset += swprintf_s(buffer + offset, bufferCount - offset,
				L"%lsIB %08x  Draw %016llx\nFirstIndex %u  IndexCount %u  BaseVertex %d"
				L"\nFirstInstance %u  InstanceCount %u\nIndexFormat %u  IBViewBytes %u  %ls",
				first ? L"" : L"   ", ib->referenceHash, static_cast<unsigned long long>(ib->drawHash),
				visit.boundFirstIndex, key.indexCount, key.baseVertex, key.firstInstance, key.instanceCount,
				visit.format, visit.viewBytes, visit.indirect ? L"Indirect" : L"Direct");
			offset += swprintf_s(buffer + offset, bufferCount - offset, L"\n%ls %llu",
				browse.relative ? L"ViewIndexByteOffset" : L"IndexByteOffset",
				static_cast<unsigned long long>(browse.range.indexByteOffset));
			first = false;
		} else if (!gIB.ordered.empty()) {
			offset += swprintf_s(buffer + offset, bufferCount - offset,
				L"%lsIB selection not submitted", first ? L"" : L"   ");
			first = false;
		}
		if (const auto *visit = SelectedIaVisitLocked(gVB)) {
			const auto &key = gVB.selected;
			const auto &ranges = gVB.active.find(key.buffer)->second;
			offset += swprintf_s(buffer + offset, bufferCount - offset,
				L"%lsVB %08x", first ? L"" : L"   ", vb);
			if (gVB.rangeSelected) {
				offset += swprintf_s(buffer + offset, bufferCount - offset,
					L"\nRange %zu/%zu  %016llx  Slot %u", DisplayRangeIndexLocked(gVB, ranges), ranges.size(),
					static_cast<unsigned long long>(VertexRangeHash(key)), key.vertexSlot);
				if (key.indexed) {
					offset += swprintf_s(buffer + offset, bufferCount - offset,
						L"\nDraw %016llx  FirstIndex %u  IndexCount %u  BaseVertex %d",
						static_cast<unsigned long long>(visit->indexDrawHash), key.firstIndex, key.indexCount, key.baseVertex);
				} else {
					offset += swprintf_s(buffer + offset, bufferCount - offset,
						L"\nFirstVertex %u  VertexCount %u", key.firstIndex, key.indexCount);
				}
				offset += swprintf_s(buffer + offset, bufferCount - offset,
					L"\nFirstInstance %u  InstanceCount %u\nStride %u  VBViewBytes %u  %ls",
					key.firstInstance, key.instanceCount, visit->stride, visit->viewBytes,
					visit->indirect ? L"Indirect" : L"Direct");
			} else {
				offset += swprintf_s(buffer + offset, bufferCount - offset, L"  Ranges %zu (Ctrl+Num/ *)", ranges.size());
			}
		}
	}
	ReleaseSRWLockShared(&gHuntLock);
}
