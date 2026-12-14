#pragma once


// Top-level resource dump orchestrator.
// Split out of Resources/DX12ResourceDump.h; include that umbrella header from existing code.
#include "../DX12Runtime.h"
#include "../../Core/CommandState/DX12AnalysisOptions.h"
#include "../../Config/DX12HuntingHotkeys.h"
#include <d3d11.h>
#include <map>
#include <set>
#include <tuple>

class DX12ResourceDump
{
public:
static bool IsDiscoveryDuplicateTask(const DumpTask &task)
{
	if (task.sourceKind == DumpTaskSource::Resource)
		return task.binding.bindSpace == "hunting_resource";
	if (task.sourceKind != DumpTaskSource::Descriptor)
		return false;
	return task.binding.bindSpace == "hunting_metadata" ||
		task.binding.bindSpace == "hunting_resource";
}

static bool IsComputeCbvSrvUavBinding(const DX12FrameResourceBinding &binding)
{
	return binding.bindSpace == "compute_cbv_srv_uav";
}

static bool IsComputeCbvSrvUavBufferBinding(const DX12FrameResourceBinding &binding)
{
	if (!DX12ResourceDump::IsComputeCbvSrvUavBinding(binding))
		return false;
	return binding.hasDescriptor &&
		binding.descriptor.hasResourceDesc &&
		binding.descriptor.resourceDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER;
}

static bool IsComputeCbvSrvUavBufferTask(const DumpTask &task)
{
	return task.sourceKind == DumpTaskSource::Descriptor &&
		DX12ResourceDump::IsComputeCbvSrvUavBufferBinding(task.binding);
}

static void ResolveRootBufferMetadata(DX12FrameResourceBinding &binding)
{
	auto &descriptor = binding.descriptor;
	if (binding.rootDescriptor && !descriptor.resource && binding.gpuVirtualAddress) {
		DX12BufferResourceSummary resource{};
		if (DX12ResolveBufferResourceByGpuVa(binding.gpuVirtualAddress, 1, &resource)) {
			descriptor.resource = resource.resource;
			descriptor.viewResourceGeneration = resource.resourceGeneration;
			descriptor.hasResourceDesc = resource.hasResourceDesc;
			descriptor.resourceDesc = resource.resourceDesc;
			descriptor.resourceOffset = resource.resourceOffset;
			descriptor.gpuVirtualAddress = binding.gpuVirtualAddress;
			descriptor.viewSize = resource.resourceDesc.Width - resource.resourceOffset;
		}
	}
}

static void WriteMetadataBinding(DX12FrameResourceBinding binding, DX12ResourceDumpIndexWriter *descriptions = nullptr,
	const DX12FrameOutputBinding *output = nullptr, const char *note = "gpu_copy_not_requested")
{
	ResolveRootBufferMetadata(binding);
	const auto &descriptor = binding.descriptor;
	const UINT64 offset = descriptor.bufferViewBytes ? descriptor.bufferViewOffset : descriptor.resourceOffset;
	const UINT64 bytes = descriptor.bufferViewBytes ? descriptor.bufferViewBytes : descriptor.viewSize;
	if (descriptions) {
		DumpTask task;
		task.sourceKind = output ? DumpTaskSource::Output : DumpTaskSource::Descriptor;
		if (output)
			task.outputBinding = *output;
		task.binding = binding;
		descriptions->WriteIndexRow(nullptr, "metadata", task, descriptor.resourceDesc, offset, bytes,
			static_cast<D3D12_RESOURCE_STATES>(descriptor.currentState), descriptor.hasCurrentState,
			nullptr, nullptr, note);
		return;
	}
	DX12FrameAnalysisManifest::WriteResourceBinding(binding, descriptor.resourceDesc, offset, bytes,
		static_cast<D3D12_RESOURCE_STATES>(descriptor.currentState), descriptor.hasCurrentState,
		nullptr, "metadata", "gpu_copy_not_requested");
}

static bool HandleTextureDescription(unsigned options, const DX12FrameResourceBinding &binding,
	const DX12FrameOutputBinding *output, DX12ResourceDumpIndexWriter &writer)
{
	using namespace DX12AnalysisOptions;
	if (!(options & Description))
		return false;
	if (binding.descriptor.resourceDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D)
		return !TextureDds(options);
	if (!writer.PinTexture(binding, output)) {
		WriteMetadataBinding(binding, &writer, output, "unavailable_allocation");
		return true;
	}
	if (TextureDds(options))
		return false;
	WriteMetadataBinding(binding, &writer, output);
	return true;
}

struct CpuIaReadbackBatch
{
	using ViewKey = std::tuple<UINT64, UINT64, UINT64>;
	Microsoft::WRL::ComPtr<ID3D12Device> device;
	std::map<ViewKey, size_t> byView;
	std::vector<DumpTask> tasks;
	std::vector<std::vector<DumpTask>> aliases;
};

static bool WriteFrameUpload(const wchar_t *dir, UINT64 captureId, const DX12FrameUpload &upload,
	const wchar_t *name, const void *bytes, size_t size, const char *origin)
{
	DumpTask task;
	task.copyBytes = size;
	task.isTexture = upload.rows != 0;
	if (task.isTexture) {
		task.desc = upload.surface;
		task.textureLayouts.push_back({0, {task.desc.Format, static_cast<UINT>(task.desc.Width), task.desc.Height, 1, upload.rowPitch}});
		task.textureRows.push_back(upload.rows);
		task.textureRowSizes.push_back(upload.rowBytes);
	}
	const std::wstring path = std::wstring(dir) + L"\\" + name;
	const bool written = DX12ResourceDumpFileWriter::WritePrimaryFile(path.c_str(), task, bytes);
	DX12FrameAnalysis::LogCaptureFunc(captureId, "FrameUpload",
		"\"type\":\"upload\",\"origin\":\"%s\",\"cmdlist\":\"%p\",\"resource\":\"%p\",\"source\":\"%p\","
		"\"source_offset\":%llu,\"offset\":%llu,\"gpu_base\":\"0x%llx\",\"subresource\":%u,\"bytes\":%zu,"
		"\"width\":%llu,\"height\":%u,\"format\":%u,\"file\":\"%S\",\"written\":%s",
		origin, upload.commandList, upload.destination, upload.source, upload.sourceOffset, upload.destinationOffset,
		upload.destinationGpuVa, upload.subresource, size, upload.surface.Width, upload.surface.Height,
		static_cast<UINT>(upload.surface.Format), written ? name : L"", written ? "true" : "false");
	return written;
}

static void WriteCpuUploads(const wchar_t *dir, UINT64 captureId, DX12FrameAnalysisDumpResult &result,
	size_t iaBindings = 0, size_t rootBindings = 0)
{
	UINT64 skipped = 0;
	const auto uploads = DX12FrameAnalysisState::TakeUploads(captureId, skipped);
	result.skipped += static_cast<size_t>(skipped);
	UINT number = 0;
	for (const auto &upload : uploads) {
		wchar_t name[64];
		swprintf_s(name, L"upload-%06u.%ls", ++number, upload.rows ? L"dds" : L"buf");
		if (WriteFrameUpload(dir, captureId, upload, name, upload.bytes.data(), upload.bytes.size(), "cpu_upload"))
			++result.written;
		else
			++result.failed;
	}
	DX12FrameAnalysis::LogCaptureFunc(captureId, "FrameUploadSummary",
		"\"mode\":\"%s\",\"uploads\":%zu,\"ia_bindings\":%zu,\"root_bindings\":%zu,\"skipped_uploads\":%llu",
		DX12FrameAnalysisState::IsCpuOnly() ? "cpu_upload" : "descriptor_bindings", uploads.size(), iaBindings, rootBindings, skipped);
}

template <typename IaRows>
static void WriteIaInputLayouts(const IaRows &rows, UINT64 captureId)
{
	std::unordered_set<UINT64> written;
	for (const auto &row : rows) {
		if (row.psoIndex && !row.inputLayout.elements.empty() && written.insert(row.psoIndex).second)
			DX12FrameAnalysisManifest::WriteIaInputLayout(row.psoIndex, row.inputLayout, captureId);
	}
}

static DX12FrameAnalysisDumpResult DumpCpuFrame(const wchar_t *dir, UINT64 captureId, bool metadataOnly)
{
	const auto frame = DX12FrameAnalysisState::TakeCpuFrame(captureId);
	const auto &calls = frame.calls;
	std::vector<DX12FrameResourceBinding> roots;
	std::vector<FlatBufferRow> rows;
	std::unordered_set<std::string> seen;
	BindingEvent event;
	for (const auto &call : calls) {
		event.kind = call.compute ? "dispatch" : call.indexed ? "draw_indexed" : "draw";
		event.serial = call.serial;
		event.drawId = call.compute ? 0 : call.serial;
		event.dispatchId = call.compute ? call.serial : 0;
		event.resourceIdentityLimit = call.resourceIdentityLimit;
		event.commandList = call.list;
		event.pipelineState = call.pipeline;
		event.graphicsRootSignature = call.compute ? nullptr : call.rootSignature;
		event.computeRootSignature = call.compute ? call.rootSignature : nullptr;
		event.shaderInfo = call.shaderInfo;
		event.primitiveTopology = call.topology;
		event.vertexCountPerInstance = call.indexed ? 0 : call.draw.IndexCountPerInstance;
		event.indexCountPerInstance = call.indexed ? call.draw.IndexCountPerInstance : 0;
		event.startVertexLocation = call.indexed ? 0 : call.draw.StartIndexLocation;
		event.startIndexLocation = call.indexed ? call.draw.StartIndexLocation : 0;
		event.baseVertexLocation = call.draw.BaseVertexLocation;
		event.instanceCount = call.draw.InstanceCount;
		event.startInstanceLocation = call.draw.StartInstanceLocation;
		event.indexBuffer = call.ib;
		event.indexBufferValid = call.ib.BufferLocation != 0;
		DX12FrameAnalysisManifest::WriteCall(event.kind.c_str(),
			call.serial, event.drawId, event.dispatchId, call.list, call.pipeline, call.shaderInfo,
			call.topology, event.vertexCountPerInstance, event.indexCountPerInstance, event.startVertexLocation,
			event.startIndexLocation, event.baseVertexLocation, event.instanceCount, event.startInstanceLocation,
			call.dispatch.ThreadGroupCountX, call.dispatch.ThreadGroupCountY, call.dispatch.ThreadGroupCountZ,
			event.indexBufferValid, call.ib.BufferLocation, call.ib.SizeInBytes, call.ib.Format);
		if (call.huntDrawHash)
			DX12FrameAnalysis::LogCaptureFunc(captureId, "DrawHuntIdentity",
				"\"call_index\":%llu,\"draw_hash\":\"%016llx\",\"browse_ib_hash\":\"%08x\"",
				static_cast<unsigned long long>(call.serial), static_cast<unsigned long long>(call.huntDrawHash), call.browseIbHash);
		for (const auto &constants : call.inlineConstants)
			DX12FrameAnalysisManifest::WriteRootConstants(call.serial, call.compute, constants, captureId);
		if (!call.compute) {
			for (UINT slot = 0; slot < call.vb.size(); ++slot) {
				event.vertexBuffers[slot] = call.vb[slot];
				event.vertexBufferValid[slot] = call.vb[slot].BufferLocation != 0;
				if (event.vertexBufferValid[slot])
					DX12BindingFrameExport::AddFrameIaBufferRow(&rows, event, "VB", slot);
			}
			if (event.indexBufferValid)
				DX12BindingFrameExport::AddFrameIaBufferRow(&rows, event, "IB", 0);
		}
		for (const auto &root : call.roots) {
			const RootDescriptorState descriptor{true, root.slot, root.type, root.address};
			DX12BindingResourceExport::CollectFrameRootDescriptorBinding(&roots, event,
				call.compute ? "compute_root" : "graphics_root", descriptor, &seen);
		}
	}
	WriteIaInputLayouts(rows, captureId);
	DX12FrameAnalysisDumpResult result;
	result.capturedCalls = calls.size();
	const DX12AnalysisOptions::Selection selection{DX12HuntingHotkeys::Instance().FrameCaptureSettings()};
	using namespace DX12AnalysisOptions;
	DX12ResourceDumpFileWriter::TextViews textViews;
	using BufferKey = std::tuple<UINT64, UINT64, UINT64, UINT64, UINT, UINT, UINT, unsigned>;
	std::map<BufferKey, std::pair<std::wstring, std::wstring>> files;
	std::map<ID3D12CommandQueue *, CpuIaReadbackBatch> readbackBatches;
	std::unordered_map<UINT64, ID3D12CommandQueue *> readbackDraws;
	constexpr UINT64 iaReadbackBudget = 64ull << 20;
	constexpr UINT64 rootReadbackBudget = 128ull << 20;
	constexpr size_t iaReadbackLimit = 128;
	constexpr size_t rootReadbackLimit = 1024;
	UINT64 iaReadbackBytes = 0, rootReadbackBytes = 0;
	size_t iaReadbackCount = 0, rootReadbackCount = 0;
	if (!metadataOnly && DX12FrameAnalysisState::MatchesUploadTarget(nullptr)) {
		for (const auto &call : calls) {
			if (frame.queues.contains(call.submittedQueue))
				readbackDraws.emplace(call.serial, call.submittedQueue);
		}
	}
	DX12ResourceDumpIndexWriter indexWriter(dir, captureId, selection);
	auto writeBufferResult = [&](const DumpTask &task, const char *status, const char *note) {
		indexWriter.WriteIndexRow(nullptr, status, task, task.desc, task.sourceOffset, task.copyBytes,
			task.sourceState, task.stateKnown, nullptr, task.primaryFile.empty() ? nullptr : task.primaryFile.c_str(),
			note, task.textFile.empty() ? nullptr : task.textFile.c_str());
	};
	auto stageReadback = [&](DumpTask &task, UINT64 address, UINT64 generation, UINT64 eventSerial,
		bool hasHeap, UINT heapType) {
		const bool ia = task.sourceKind == DumpTaskSource::InputAssembler;
		auto &readbackBytes = ia ? iaReadbackBytes : rootReadbackBytes;
		auto &readbackCount = ia ? iaReadbackCount : rootReadbackCount;
		const auto readbackBudget = ia ? iaReadbackBudget : rootReadbackBudget;
		const auto readbackLimit = ia ? iaReadbackLimit : rootReadbackLimit;
		const auto submission = readbackDraws.find(eventSerial);
		if (submission == readbackDraws.end())
			return ia ? "ia_submission_queue_unavailable" : "root_submission_queue_unavailable";
		const auto [batchEntry, firstForQueue] = readbackBatches.try_emplace(submission->second);
		auto &batch = batchEntry->second;
		if (firstForQueue)
			submission->second->GetDevice(IID_PPV_ARGS(&batch.device));
		const CpuIaReadbackBatch::ViewKey key{address, task.copyBytes, generation};
		if (const auto existing = batch.byView.find(key); existing != batch.byView.end()) {
			batch.aliases[existing->second].push_back(std::move(task));
			return static_cast<const char *>(nullptr);
		}
		const bool uploadHeap = hasHeap && (heapType == D3D12_HEAP_TYPE_UPLOAD || heapType == D3D12_HEAP_TYPE_GPU_UPLOAD);
		if (!batch.device || !hasHeap || (!uploadHeap && heapType != D3D12_HEAP_TYPE_DEFAULT))
			return "unsupported_readback_heap";
		if (readbackCount >= readbackLimit || task.copyBytes > readbackBudget - readbackBytes)
			return "frame_readback_budget";
		if (!DX12ResourceDumpPrepare::RetainTaskSource(&task))
			return task.skipNote;
		// A fresh direct submission promotes a buffer that decayed to COMMON.
		// CPU-visible upload heaps can be mapped without a GPU copy.
		task.sourceState = uploadHeap ? D3D12_RESOURCE_STATE_GENERIC_READ : D3D12_RESOURCE_STATE_COMMON;
		task.stateKnown = uploadHeap;
		task.needsBarrier = false;
		if (uploadHeap) {
			task.directMap = true;
			task.readbackOffset = task.sourceOffset;
			readbackBytes += task.copyBytes;
		} else if (!DX12ResourceDumpPrepare::CreateReadbackForTask(batch.device.Get(), &task, &readbackBytes)) {
			DX12ResourceDumpPrepare::ReleaseTask(&task);
			return task.skipNote;
		}
		batch.byView.emplace(key, batch.tasks.size());
		batch.tasks.push_back(std::move(task));
		batch.aliases.emplace_back();
		++readbackCount;
		return static_cast<const char *>(nullptr);
	};
	for (const auto &row : rows) {
		const auto buffer = DX12BindingFrameExport::FrameIaBufferFromFlatRow(row);
		const unsigned options = selection.Options(buffer.drawId, 0);
		if (!metadataOnly && !(options & (buffer.role == "VB" ? Vb : Ib)))
			continue;
		DumpTask task;
		task.sourceKind = DumpTaskSource::InputAssembler;
		task.iaBuffer = buffer;
		const bool resolved = DX12ResourceDumpPrepare::FillIaDumpTask(buffer, &task);
		task.bufferFormats = BufferFormats(options);
		if (!metadataOnly && resolved && task.bufferFormats && task.copyBytes <= DX12FrameAnalysisState::UploadBudget) {
			const auto &resource = task.iaBuffer.resource;
			const UINT64 generation = resource.resourceGeneration;
			if (!generation || !buffer.resourceIdentityLimit || generation > buffer.resourceIdentityLimit) {
				writeBufferResult(task, "metadata", "allocation_not_alive_at_draw");
				++result.skipped;
				continue;
			}
			const BufferKey key{buffer.viewGpuVa, task.copyBytes, generation,
				buffer.psoIndex, buffer.slot, buffer.stride, buffer.format, task.bufferFormats};
			auto [file, inserted] = files.try_emplace(key);
			if (inserted) {
				const uint8_t *data = nullptr;
				size_t size = 0;
				if (DX12TryGetBufferContent(buffer.viewGpuVa, task.copyBytes, &data, &size) && size == task.copyBytes) {
					DX12ResourceDumpFileWriter::WriteMappedBindings(dir, task, {}, data, textViews);
					file->second = {task.primaryFile, task.textFile};
					if (task.primaryFile.empty())
						++result.failed;
					else
						++result.written;
				}
			}
			const auto &[primary, text] = file->second;
			if (!primary.empty()) {
				task.primaryFile = primary;
				task.textFile = text;
				writeBufferResult(task, "dumped", "cpu_buffer_cache");
				continue;
			}

			const char *reason = stageReadback(task, buffer.viewGpuVa, generation, buffer.eventSerial,
				resource.hasResourceHeapType, resource.resourceHeapType);
			if (reason) {
				writeBufferResult(task, "metadata", reason);
				++result.skipped;
			}
		} else if (!metadataOnly && resolved) {
			indexWriter.WriteIndexRow(nullptr, "metadata", task, task.desc, task.sourceOffset, task.copyBytes,
				task.sourceState, task.stateKnown, nullptr, nullptr, "upload_capture");
		} else {
			DX12FrameAnalysisManifest::WriteIaBinding(buffer, task.desc, task.sourceOffset, buffer.viewSize,
				task.sourceState, task.stateKnown, nullptr, nullptr, nullptr, captureId);
		}
	}
	for (const auto &root : roots) {
		const unsigned options = selection.Options(root.drawId, root.dispatchId);
		const auto kind = DX12ResourceDumpCore::BindingOption(DX12ResourceDumpCore::BindingKindName(root));
		if (metadataOnly || !(options & kind) || !BufferFormats(options)) {
			WriteMetadataBinding(root, nullptr, nullptr, "root_gpu_address");
			continue;
		}
		DumpTask task;
		if (!DX12ResourceDumpPrepare::FillDescriptorDumpTask(nullptr, root, &task) || !task.copyBytes) {
			WriteMetadataBinding(root, nullptr, nullptr, "unresolved_root_buffer");
			++result.skipped;
			continue;
		}
		task.bufferFormats = BufferFormats(options);
		const auto &descriptor = task.binding.descriptor;
		const UINT64 generation = descriptor.viewResourceGeneration;
		if (!generation || !root.resourceIdentityLimit || generation > root.resourceIdentityLimit) {
			writeBufferResult(task, "metadata", "allocation_not_alive_at_draw");
			++result.skipped;
			continue;
		}
		const char *reason = stageReadback(task, root.gpuVirtualAddress, generation, root.eventSerial,
			descriptor.hasResourceHeapType, descriptor.resourceHeapType);
		if (reason) {
			writeBufferResult(task, "metadata", reason);
			++result.skipped;
		}
	}
	bool readbackAborted = false;
	for (auto &[queue, batch] : readbackBatches) {
		if (!readbackAborted)
			DX12ResourceDumpGpuCopy::ExecuteReadbackCopyTasks(batch.device.Get(), queue, &batch.tasks, nullptr, &readbackAborted);
		for (size_t i = 0; i < batch.tasks.size(); ++i) {
			auto &task = batch.tasks[i];
			std::vector<DumpTask *> aliases;
			for (auto &alias : batch.aliases[i])
				aliases.push_back(&alias);
			const bool written = (task.copied || task.directMap) && DX12ResourceDumpFileWriter::MapAndWriteTask(dir, &task, aliases, textViews);
			const char *method = task.directMap ? "upload_heap_map" :
				task.sourceKind == DumpTaskSource::InputAssembler ? "ia_gpu_readback" : "root_gpu_readback";
			const char *note = task.skipNote ? task.skipNote : written ? method : "readback_failed";
			writeBufferResult(task, written ? "dumped" : "metadata", note);
		for (const auto *alias : aliases)
			writeBufferResult(*alias, alias->primaryFile.empty() ? "metadata" : "dumped", alias->skipNote ? alias->skipNote : note);
			if (written)
				++result.written;
			else
				++result.failed;
		}
		DX12ResourceDumpPrepare::ReleaseTasks(&batch.tasks);
	}

	if (textViews.deferred)
		DX12FrameAnalysis::LogJsonFunc("BufferTextBudget", "\"text_views_deferred\":%llu",
			static_cast<unsigned long long>(textViews.deferred));
	WriteCpuUploads(dir, captureId, result, rows.size(), roots.size());
	result.ok = result.failed == 0;
	return result;
}

static DX12FrameAnalysisDumpResult DumpCurrentFrameResources(const wchar_t *dir, UINT64 captureId)
{
	DX12FrameAnalysisDumpResult result;
	if (!dir)
	{
		result.reason = "missing_directory";
		return result;
	}
	if (DX12FrameAnalysisState::IsCpuOnly())
		return DumpCpuFrame(dir, captureId, DX12Mcp::MetadataOnlyFrame(dir));

	DX12StageGates::CaptureDescriptorReadScope descriptorReads;
	std::vector<DX12FrameResourceBinding> bindings;
	DX12BindingResourceExport::GetCurrentFrameResourceBindings(&bindings);
	std::vector<DX12FrameIaBufferBinding> iaBuffers;
	DX12BindingFrameExport::GetCurrentFrameIaBuffersWithResourceBindings(&iaBuffers, bindings);
	WriteIaInputLayouts(iaBuffers, captureId);
	std::vector<DX12FrameOutputBinding> outputBindings;
	DX12BindingResourceExport::GetCurrentFrameOutputBindings(&outputBindings);

	if (DX12Mcp::MetadataOnlyFrame(dir)) {
		for (const auto &binding : bindings)
			WriteMetadataBinding(binding);
		for (auto &buffer : iaBuffers) {
			if (!buffer.resolved)
				buffer.resolved = DX12BindingFrameExport::ResolveIaBufferResourceSummary(buffer, &buffer.resource);
			const auto &resource = buffer.resource;
			DX12FrameAnalysisManifest::WriteIaBinding(buffer, resource.resourceDesc, buffer.viewOffset,
				buffer.viewSize, static_cast<D3D12_RESOURCE_STATES>(resource.currentState),
				resource.hasCurrentState, nullptr);
		}
		for (const auto &output : outputBindings)
			WriteMetadataBinding(DX12ResourceDumpCore::ResourceBindingFromOutputBinding(output));
		DX12FrameAnalysis::LogJsonFunc("McpMetadataOnly",
			"\"bindings\":%zu,\"ia\":%zu,\"outputs\":%zu", bindings.size(), iaBuffers.size(), outputBindings.size());
		result.ok = true;
		return result;
	}

	wchar_t resourceDir[MAX_PATH];
	wcsncpy_s(resourceDir, dir, _TRUNCATE);
	if (!DX12ResourceDumpCore::EnsureDirectory(resourceDir)) {
		DX12FrameAnalysis::LogJsonFunc("ResourceDump",
			"\"status\":\"failed\",\"reason\":\"resource_dir_create_failed\",\"error\":%lu",
			GetLastError());
		result.failed = 1;
		result.reason = "resource_dir_create_failed";
		return result;
	}
	wchar_t dedupeDir[MAX_PATH];
	if (!DX12ResourceDumpCore::GetDedupedDirectory(dir, dedupeDir, ARRAYSIZE(dedupeDir))) {
		const DWORD error = GetLastError();
		DX12FrameAnalysis::LogJsonFunc("ResourceDump",
			"\"status\":\"failed\",\"reason\":\"dedupe_dir_create_failed\",\"error\":%lu", error);
		result.failed = 1;
		result.reason = "dedupe_dir_create_failed";
		return result;
	}

	const auto selection = DX12AnalysisOptions::Snapshot();
	DX12ResourceDumpIndexWriter indexWriter(dedupeDir, captureId, selection);
	if (selection.settings.options != DX12AnalysisOptions::DefaultOptions || !selection.masks[0].empty() || !selection.masks[1].empty()) {
		using namespace DX12AnalysisOptions;
		std::erase_if(iaBuffers, [&](const auto &buffer) {
			const unsigned opts = selection.Options(buffer.drawId, 0);
			if (!(opts & (buffer.role == "VB" ? Vb : Ib)))
				return true;
			if (BufferFormats(opts))
				return false;
			if (opts & Description) {
				DumpTask task;
				task.sourceKind = DumpTaskSource::InputAssembler;
				task.iaBuffer = buffer;
				auto &ia = task.iaBuffer;
				if (!ia.resolved)
					ia.resolved = DX12BindingFrameExport::ResolveIaBufferResourceSummary(ia, &ia.resource);
				indexWriter.WriteIndexRow(nullptr, "metadata", task, ia.resource.resourceDesc, ia.viewOffset, ia.viewSize,
					static_cast<D3D12_RESOURCE_STATES>(ia.resource.currentState), ia.resource.hasCurrentState,
					nullptr, nullptr, "gpu_copy_not_requested");
			}
			return true;
		});
		std::erase_if(outputBindings, [&](const auto &binding) {
			const unsigned opts = selection.Options(binding.drawId, binding.dispatchId);
			if (!(opts & DX12ResourceDumpCore::BindingOption(binding.kind)))
				return true;
			const auto dim = binding.descriptor.resourceDesc.Dimension;
			if (dim == D3D12_RESOURCE_DIMENSION_BUFFER)
				return !BufferFormats(opts);
			return (opts & Description) && HandleTextureDescription(opts,
				DX12ResourceDumpCore::ResourceBindingFromOutputBinding(binding), &binding, indexWriter);
		});
		std::erase_if(bindings, [&](const auto &binding) {
			const auto kind = DX12ResourceDumpCore::BindingOption(DX12ResourceDumpCore::BindingKindName(binding));
			const unsigned opts = selection.Options(binding.drawId, binding.dispatchId);
			const bool buffer = binding.rootDescriptor || binding.descriptor.resourceDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER;
			if (opts == DefaultOptions)
				return false;
			if (!(opts & kind))
				return true;
			if (!buffer)
				return HandleTextureDescription(opts, binding, nullptr, indexWriter);
			if (BufferFormats(opts))
				return false;
			if (opts & Description)
				WriteMetadataBinding(binding, &indexWriter);
			return true;
		});
	}

	constexpr UINT64 frameReadbackBudget = 0;
	UINT64 frameReadbackBytes = 0;
	const char *dumpMode = DX12RuntimeState::IsModMode() ? "Mod" : "Hunting";
	DX12FrameAnalysis::LogJsonFunc("ResourceDump",
		"\"mode\":\"%s\",\"bindings\":%zu,\"ia\":%zu,\"outputs\":%zu,\"frameReadbackBudget\":%llu,\"unsafeCopy\":%u,\"gpuCopy\":%u,\"stateTracking\":1",
		dumpMode,
		bindings.size(), iaBuffers.size(), outputBindings.size(),
		static_cast<unsigned long long>(frameReadbackBudget),
		1,
		1);
	DX12_LOG("DX12ResourceDump",
		"\"bindings\":%zu,\"ia\":%zu,\"outputs\":%zu,\"frameReadbackBudget\":%llu",
		bindings.size(), iaBuffers.size(), outputBindings.size(),
		static_cast<unsigned long long>(frameReadbackBudget));

	ID3D12CommandQueue *queue = DX12CommandQueueState::Acquire();
	ID3D12Device *device = nullptr;
	if (!queue || FAILED(queue->GetDevice(IID_PPV_ARGS(&device))) || !device) {
		DX12FrameAnalysis::LogJsonFunc("ResourceDump",
			"\"status\":\"failed\",\"reason\":\"missing_command_queue\"");
		if (queue)
			queue->Release();
		result.failed = 1;
		result.reason = "missing_command_queue";
		return result;
	}

	std::vector<DumpTask> tasks;
	std::vector<DumpTask> duplicateTasks;
	std::vector<DumpTask> skippedTasks;
	std::unordered_map<std::string, size_t> canonicalTaskByKey;
	UINT duplicates = 0;
	UINT candidateCbv = 0;
	UINT candidateSrv = 0;
	UINT candidateUav = 0;
	UINT candidateTextures = 0;
	UINT candidateRtv = 0;
	UINT candidateDsv = 0;
	UINT bindingTasksQueued = 0;
	UINT iaTasksQueued = 0;
	UINT outputTasksQueued = 0;
	UINT resourceTasksQueued = 0;
	UINT iaCandidates = 0;
	UINT iaResolvedCandidates = 0;
	UINT iaDuplicateAliases = 0;
	UINT iaKeyBuildFailures = 0;
	UINT untrackedDescriptorSlots = 0;
	UINT untrackedComputeUavSlots = 0;
	UINT computeBindingCandidates = 0;
	UINT computeBufferBindingCandidates = 0;
	UINT computeBindingResolved = 0;
	UINT computeCbvBufferCandidates = 0;
	UINT computeSrvBufferCandidates = 0;
	UINT computeUavBufferCandidates = 0;

	for (const DX12FrameResourceBinding &binding : bindings) {
		if (DX12ResourceDump::IsComputeCbvSrvUavBinding(binding)) {
			computeBindingCandidates++;
			if (binding.hasDescriptor)
				computeBindingResolved++;
			if (DX12ResourceDump::IsComputeCbvSrvUavBufferBinding(binding)) {
				computeBufferBindingCandidates++;
				if (binding.descriptor.kind == DescriptorKind::CBV)
					computeCbvBufferCandidates++;
				else if (binding.descriptor.kind == DescriptorKind::SRV)
					computeSrvBufferCandidates++;
				else if (binding.descriptor.kind == DescriptorKind::UAV)
					computeUavBufferCandidates++;
			}
		}
		if (!DX12ResourceDumpPolicy::ShouldDumpBinding(binding)) {
			if (!binding.hasDescriptor && !binding.rootDescriptor &&
					(binding.bindSpace == "compute_cbv_srv_uav" ||
					 binding.bindSpace == "graphics_cbv_srv_uav")) {
				DumpTask skipped;
				skipped.sourceKind = DumpTaskSource::Descriptor;
				skipped.binding = binding;
				skipped.skipNote = "untracked_descriptor";
				skippedTasks.push_back(std::move(skipped));
				untrackedDescriptorSlots++;
				if (binding.bindSpace == "compute_cbv_srv_uav" &&
						binding.rangeType == D3D12_DESCRIPTOR_RANGE_TYPE_UAV)
					untrackedComputeUavSlots++;
			}
			continue;
		}
		const char *bindingKind = DX12ResourceDumpCore::BindingKindName(binding);
		if (!strcmp(bindingKind, DescriptorKind::CBV.data()))
			candidateCbv++;
		else if (!strcmp(bindingKind, DescriptorKind::SRV.data()))
			candidateSrv++;
		else if (!strcmp(bindingKind, DescriptorKind::UAV.data()))
			candidateUav++;
		if (binding.descriptor.hasResourceDesc &&
			IsTextureResourceDimension(binding.descriptor.resourceDesc.Dimension))
			candidateTextures++;
		if (!binding.hasDescriptor && !binding.rootDescriptor) {
			DumpTask skipped;
			skipped.binding = binding;
			skipped.skipNote = "untracked_descriptor";
			skippedTasks.push_back(std::move(skipped));
			continue;
		}

		char key[128];
		if (binding.rootDescriptor) {
			sprintf_s(key, "root|0x%llx",
				static_cast<unsigned long long>(binding.gpuVirtualAddress));
		} else {
			DX12ResourceDumpNaming::BuildBindingDedupeKeyForCurrentMode(binding, key, ARRAYSIZE(key));
		}
		auto canonicalIt = canonicalTaskByKey.find(key);
		if (canonicalIt != canonicalTaskByKey.end()) {
			DumpTask duplicate;
			duplicate = tasks[canonicalIt->second];
			duplicate.readback = nullptr;
			duplicate.sourceRetained = false;
			duplicate.keepReadbackAlive = false;
			duplicate.binding = binding;
			if (binding.rootDescriptor) {
				duplicate.binding.hasDescriptor = true;
				duplicate.binding.descriptor = tasks[canonicalIt->second].binding.descriptor;
			}
			duplicate.sourceKind = DumpTaskSource::Descriptor;
			duplicate.dedupeKey = key;
			wchar_t fileName[MAX_PATH];
			DX12ResourceDumpNaming::BuildFileName(duplicate, fileName, ARRAYSIZE(fileName));
			duplicate.fileName = fileName;
			duplicate.skipNote = "already_dumped";
			duplicateTasks.push_back(std::move(duplicate));
			duplicates++;
			continue;
		}

		DumpTask task;
		task.dumpMipmaps = selection.settings.dumpMipmaps;
		if (DX12ResourceDumpPrepare::PrepareDescriptorTaskForCurrentMode(device, binding, &task, &frameReadbackBytes)) {
			wchar_t fileName[MAX_PATH];
			DX12ResourceDumpNaming::BuildFileName(task, fileName, ARRAYSIZE(fileName));
			task.fileName = fileName;
			task.dedupeKey = key;
			canonicalTaskByKey.emplace(task.dedupeKey, tasks.size());
			bindingTasksQueued++;
			tasks.push_back(std::move(task));
		} else {
			if (task.skipNote == nullptr)
				task.skipNote = "unsupported_or_no_resource_pointer";
			skippedTasks.push_back(std::move(task));
		}
	}
	DX12FrameAnalysis::LogJsonFunc("ResourceDumpComputeBindingsCollected",
		"\"bindings\":%u,\"resolved\":%u,\"buffer_bindings\":%u,\"cbv_buffers\":%u,\"srv_buffers\":%u,\"uav_buffers\":%u,\"queued_so_far\":%u,\"untracked_compute_uav\":%u",
		computeBindingCandidates,
		computeBindingResolved,
		computeBufferBindingCandidates,
		computeCbvBufferCandidates,
		computeSrvBufferCandidates,
		computeUavBufferCandidates,
		bindingTasksQueued,
		untrackedComputeUavSlots);

	for (const DX12FrameIaBufferBinding &buffer : iaBuffers) {
		iaCandidates++;
		DX12BufferResourceSummary iaResource = {};
		const bool iaResolved =
			DX12BindingFrameExport::ResolveIaBufferResourceSummary(buffer, &iaResource);
		if (iaResolved)
			iaResolvedCandidates++;
		char key[128];
		const bool keyBuilt = DX12ResourceDumpNaming::BuildIaBufferDedupeKey(
			buffer, &iaResource, iaResolved, key, ARRAYSIZE(key));
		if (!keyBuilt) {
			iaKeyBuildFailures++;
			DumpTask skipped;
			skipped.sourceKind = DumpTaskSource::InputAssembler;
			skipped.iaBuffer = buffer;
			skipped.skipNote = "ia_dedupe_key_build_failed";
			DX12FrameAnalysis::LogJsonFunc("IaBindingPrepareSkipped",
				"\"call_index\":%llu,\"role\":\"%s\",\"view_gpu\":\"0x%llx\",\"view_bytes\":%llu,\"draw_gpu\":\"0x%llx\",\"draw_bytes\":%llu,\"fmt\":%u,\"stride\":%u,\"resolved\":%u,\"note\":\"%s\"",
				static_cast<unsigned long long>(buffer.eventSerial),
				buffer.role.c_str(),
				static_cast<unsigned long long>(buffer.viewGpuVa),
				static_cast<unsigned long long>(buffer.viewSize),
				static_cast<unsigned long long>(buffer.drawGpuVa),
				static_cast<unsigned long long>(buffer.drawSize),
				buffer.format,
				buffer.stride,
				iaResolved ? 1 : 0,
				skipped.skipNote);
			skippedTasks.push_back(std::move(skipped));
			continue;
		}
		auto canonicalIt = canonicalTaskByKey.find(key);
		if (canonicalIt != canonicalTaskByKey.end()) {
			DumpTask duplicate;
			duplicate = tasks[canonicalIt->second];
			duplicate.readback = nullptr;
			duplicate.sourceRetained = false;
			duplicate.keepReadbackAlive = false;
			duplicate.sourceKind = DumpTaskSource::InputAssembler;
			duplicate.iaBuffer = buffer;
			duplicate.dedupeKey = key;
			wchar_t fileName[MAX_PATH];
			DX12ResourceDumpNaming::BuildFileName(duplicate, fileName, ARRAYSIZE(fileName));
			duplicate.fileName = fileName;
			duplicate.skipNote = "already_dumped";
			duplicateTasks.push_back(std::move(duplicate));
			duplicates++;
			iaDuplicateAliases++;
			continue;
		}

		DumpTask task;
		if (DX12ResourceDumpPrepare::PrepareIaBufferTaskForCurrentMode(device, buffer, &task, &frameReadbackBytes)) {
			wchar_t fileName[MAX_PATH];
			DX12BindingFrameExport::BuildIaBufferFileName(buffer, fileName, ARRAYSIZE(fileName));
			task.fileName = fileName;
			task.dedupeKey = key;
			canonicalTaskByKey.emplace(task.dedupeKey, tasks.size());
			iaTasksQueued++;
			tasks.push_back(std::move(task));
		} else {
			task.sourceKind = DumpTaskSource::InputAssembler;
			task.iaBuffer = buffer;
			if (task.skipNote == nullptr)
				task.skipNote = buffer.resolved ? "unsupported_or_no_resource_pointer" : "unresolved_gpu_va";
			if (task.skipNote && !strcmp(task.skipNote, "unresolved_gpu_va")) {
				UINT64 nearestBegin = 0;
				UINT64 nearestEnd = 0;
				UINT64 nearestResource = 0;
				const UINT64 diagnoseSize = buffer.viewSize ? buffer.viewSize :
					(buffer.drawSize ? buffer.drawSize : 1);
				const char *reason = DX12DiagnoseBufferResolveByGpuVa(
					buffer.viewGpuVa,
					diagnoseSize,
					&nearestBegin,
					&nearestEnd,
					&nearestResource);
				DX12FrameAnalysis::LogJsonFunc("IaBindingPrepareSkipped",
					"\"call_index\":%llu,\"role\":\"%s\",\"view_gpu\":\"0x%llx\",\"view_bytes\":%llu,\"draw_gpu\":\"0x%llx\",\"draw_bytes\":%llu,\"fmt\":%u,\"stride\":%u,\"resolved\":%u,\"reason\":\"%s\",\"nearest_begin\":\"0x%llx\",\"nearest_end\":\"0x%llx\",\"nearest_resource\":\"0x%llx\",\"note\":\"%s\"",
					static_cast<unsigned long long>(buffer.eventSerial),
					buffer.role.c_str(),
					static_cast<unsigned long long>(buffer.viewGpuVa),
					static_cast<unsigned long long>(buffer.viewSize),
					static_cast<unsigned long long>(buffer.drawGpuVa),
					static_cast<unsigned long long>(buffer.drawSize),
					buffer.format,
					buffer.stride,
					iaResolved ? 1 : 0,
					reason ? reason : "",
					static_cast<unsigned long long>(nearestBegin),
					static_cast<unsigned long long>(nearestEnd),
					static_cast<unsigned long long>(nearestResource),
					task.skipNote);
			} else {
				DX12FrameAnalysis::LogJsonFunc("IaBindingPrepareSkipped",
					"\"call_index\":%llu,\"role\":\"%s\",\"view_gpu\":\"0x%llx\",\"view_bytes\":%llu,\"draw_gpu\":\"0x%llx\",\"draw_bytes\":%llu,\"fmt\":%u,\"stride\":%u,\"resolved\":%u,\"note\":\"%s\"",
					static_cast<unsigned long long>(buffer.eventSerial),
					buffer.role.c_str(),
					static_cast<unsigned long long>(buffer.viewGpuVa),
					static_cast<unsigned long long>(buffer.viewSize),
					static_cast<unsigned long long>(buffer.drawGpuVa),
					static_cast<unsigned long long>(buffer.drawSize),
					buffer.format,
					buffer.stride,
					iaResolved ? 1 : 0,
					task.skipNote);
			}
			skippedTasks.push_back(std::move(task));
		}
	}
	DX12FrameAnalysis::LogJsonFunc("IaBindingsCollected",
		"\"candidates\":%u,\"resolved\":%u,\"queued\":%u,\"duplicate_aliases\":%u,\"key_failures\":%u,\"skipped_so_far\":%zu",
		iaCandidates,
		iaResolvedCandidates,
		iaTasksQueued,
		iaDuplicateAliases,
		iaKeyBuildFailures,
		skippedTasks.size());

	for (const DX12FrameOutputBinding &output : outputBindings) {
		DX12FrameResourceBinding binding = DX12ResourceDumpCore::ResourceBindingFromOutputBinding(output);
		if (!DX12ResourceDumpPolicy::ShouldDumpBinding(binding)) {
			DumpTask skipped;
			skipped.sourceKind = DumpTaskSource::Output;
			skipped.outputBinding = output;
			skipped.binding = binding;
			skipped.skipNote = output.hasDescriptor ?
				"unsupported_or_no_resource_pointer" : "untracked_output_descriptor";
			skippedTasks.push_back(std::move(skipped));
			continue;
		}
		if (binding.descriptor.kind == DescriptorKind::RTV)
			candidateRtv++;
		else if (binding.descriptor.kind == DescriptorKind::DSV)
			candidateDsv++;
		if (binding.descriptor.hasResourceDesc &&
			IsTextureResourceDimension(binding.descriptor.resourceDesc.Dimension))
			candidateTextures++;

		char key[160];
		DX12ResourceDumpNaming::BuildOutputDedupeKeyForCurrentMode(output, binding, key, ARRAYSIZE(key));
		auto canonicalIt = canonicalTaskByKey.find(key);
		if (canonicalIt != canonicalTaskByKey.end()) {
			DumpTask duplicate;
			duplicate = tasks[canonicalIt->second];
			duplicate.readback = nullptr;
			duplicate.sourceRetained = false;
			duplicate.keepReadbackAlive = false;
			duplicate.sourceKind = DumpTaskSource::Output;
			duplicate.outputBinding = output;
			duplicate.binding = binding;
			duplicate.dedupeKey = key;
			wchar_t fileName[MAX_PATH];
			DX12ResourceDumpNaming::BuildFileName(duplicate, fileName, ARRAYSIZE(fileName));
			duplicate.fileName = fileName;
			duplicate.skipNote = "already_dumped";
			duplicateTasks.push_back(std::move(duplicate));
			duplicates++;
			continue;
		}

		DumpTask task;
		task.dumpMipmaps = selection.settings.dumpMipmaps;
		if (DX12ResourceDumpPrepare::PrepareDescriptorTaskForCurrentMode(device, binding, &task, &frameReadbackBytes)) {
			task.sourceKind = DumpTaskSource::Output;
			task.outputBinding = output;
			wchar_t fileName[MAX_PATH];
			DX12ResourceDumpNaming::BuildFileName(task, fileName, ARRAYSIZE(fileName));
			task.fileName = fileName;
			task.dedupeKey = key;
			canonicalTaskByKey.emplace(task.dedupeKey, tasks.size());
			outputTasksQueued++;
			tasks.push_back(std::move(task));
		} else {
			task.sourceKind = DumpTaskSource::Output;
			task.outputBinding = output;
			if (!task.source)
				task.binding = binding;
			if (task.skipNote == nullptr)
				task.skipNote = "unsupported_or_no_resource_pointer";
			skippedTasks.push_back(std::move(task));
		}
	}

	DX12FrameAnalysis::LogJsonFunc("ResourceDumpDiscoverySkipped",
		"\"reason\":\"single_frame_event_scope\",\"metadataDescriptors\":0,\"trackedResources\":0");
	DX12FrameAnalysis::LogJsonFunc("ResourceDumpTasksQueued",
		"\"tasks\":%zu,\"binding\":%u,\"ia\":%u,\"output\":%u,\"metadataTexture\":%u,\"metadataBuffer\":%u,\"metadataTextureBytes\":%llu,\"metadataBufferBytes\":%llu,\"metadataCbvBuffer\":%u,\"metadataCbvBufferBytes\":%llu,\"metadataSrvUavBuffer\":%u,\"metadataSrvUavBufferBytes\":%llu,\"resource\":%u,\"duplicates\":%u,\"skippedSoFar\":%zu",
		tasks.size(), bindingTasksQueued, iaTasksQueued, outputTasksQueued,
		0u, 0u,
		0ull,
		0ull,
		0u,
		0ull,
		0u,
		0ull,
		resourceTasksQueued, duplicates, skippedTasks.size());

	UINT dumpedTextures = 0;
	UINT dumpedBuffers = 0;
	UINT failed = 0;
	UINT linked = 0;
	UINT skipped = 0;
	UINT skippedDiscoveryDuplicates = 0;
	UINT skippedAbortedDuplicateAliases = 0;
	UINT copiedTasks = 0;
	UINT copyFailedTasks = 0;
	UINT directMapTasks = 0;
	UINT computeBindingFilesDumped = 0;
	UINT computeBindingFilesLinked = 0;
	UINT computeBindingFilesSkipped = 0;
	UINT computeBindingFilesFailed = 0;
	bool readbackCopyOk = true;
	bool copyBatchAborted = false;
	std::vector<std::vector<DumpTask *>> aliases(tasks.size());
	auto selectFormats = [&](DumpTask &task) {
		const bool ia = task.sourceKind == DumpTaskSource::InputAssembler;
		const unsigned options = ia ? selection.Options(task.iaBuffer.drawId, 0) :
			selection.Options(task.binding.drawId, task.binding.dispatchId);
		task.bufferFormats = DX12AnalysisOptions::BufferFormats(options);
	};
	for (DumpTask &alias : duplicateTasks) {
		if (!IsDiscoveryDuplicateTask(alias)) {
			selectFormats(alias);
			aliases[canonicalTaskByKey.at(alias.dedupeKey)].push_back(&alias);
		}
	}
	DX12ResourceDumpFileWriter::TextViews textViews;
	std::set<std::pair<std::wstring, std::wstring>> loggedFileDumps;
	auto logFiles = [&](const DumpTask &task, const char *status, const char *note) {
		if (loggedFileDumps.emplace(task.primaryFile, task.textFile).second)
			DX12FrameAnalysisManifest::WriteFileDump(task.primaryFile.c_str(), task.textFile.c_str(),
				task.isTexture, task.copyBytes, status, note);
		indexWriter.WriteIndexRow(nullptr, status, task, task.desc,
			task.sourceOffset, task.copyBytes, task.sourceState, task.stateKnown,
			task.fileName.c_str(), task.primaryFile.c_str(), note, task.textFile.c_str());
	};
	copiedTasks = static_cast<UINT>(DX12ResourceDumpGpuCopy::ExecuteReadbackCopyTasks(
		device,
		queue,
		&tasks,
		&readbackCopyOk,
		&copyBatchAborted));
	for (size_t index = 0; index < tasks.size(); ++index) {
		DumpTask &task = tasks[index];
		if (task.isTexture && !task.ready && task.skipNote) {
			indexWriter.WriteIndexRow(nullptr, "skipped", task, task.desc, task.sourceOffset,
				task.copyBytes, task.sourceState, task.stateKnown, L"", L"", task.skipNote);
			skipped++;
			continue;
		}
		bool ok = task.directMap || task.copied;
		if (task.directMap)
			directMapTasks++;
		else if (task.ready && task.readback && !task.copied)
			copyFailedTasks++;
		if (!ok && !task.skipNote) {
			task.skipNote = copyBatchAborted ? "copy_aborted" : "copy_execute_failed";
		}
		if (ok) {
			selectFormats(task);
			ok = DX12ResourceDumpFileWriter::MapAndWriteTask(dedupeDir, &task,
				aliases[index], textViews);
		}

		if (ok && task.isTexture)
			dumpedTextures++;
		else if (ok)
			dumpedBuffers++;
		else
			failed++;
		if (DX12ResourceDump::IsComputeCbvSrvUavBufferTask(task)) {
			if (ok)
				computeBindingFilesDumped++;
			else
				computeBindingFilesFailed++;
		}

		if (!ok) {
			if (task.isTexture && (selection.Options(task.binding.drawId, task.binding.dispatchId) & DX12AnalysisOptions::Description))
				indexWriter.WriteIndexRow(nullptr, "skipped", task, task.desc, task.sourceOffset, task.copyBytes,
					task.sourceState, task.stateKnown, nullptr, nullptr, task.skipNote ? task.skipNote : "texture_write_failed");
			continue;
		}

		if (task.skipNote)
			failed++;
		logFiles(task, task.skipNote ? "partial" : "dumped", task.skipNote ? task.skipNote : "");
	}

	DX12FrameAnalysis::LogJsonFunc("ResourceCopyResult",
		"\"gpuCopy\":%u,\"readbackOk\":%u,\"copied\":%u,\"copyFailed\":%u,\"directMap\":%u,\"tasks\":%zu,\"duplicates\":%u,\"streamedWrite\":1",
		1,
		readbackCopyOk ? 1 : 0, copiedTasks, copyFailedTasks, directMapTasks,
		tasks.size(), duplicates);
	if (textViews.deferred)
		DX12FrameAnalysis::LogJsonFunc("BufferTextBudget", "\"text_views_deferred\":%llu",
			static_cast<unsigned long long>(textViews.deferred));

	for (DumpTask &task : duplicateTasks) {
		if (DX12ResourceDump::IsDiscoveryDuplicateTask(task)) {
			skipped++;
			skippedDiscoveryDuplicates++;
			continue;
		}

		const auto canonical = canonicalTaskByKey.find(task.dedupeKey);
		if (task.isTexture && canonical != canonicalTaskByKey.end()) {
			const DumpTask &source = tasks[canonical->second];
			task.enhancedLayout = source.enhancedLayout;
			task.sourceState = source.sourceState;
			task.stateKnown = source.stateKnown;
			if (!source.ready && source.skipNote) {
				indexWriter.WriteIndexRow(nullptr, "skipped", task, task.desc, task.sourceOffset,
					task.copyBytes, task.sourceState, task.stateKnown, L"", L"", source.skipNote);
				skipped++;
				continue;
			}
		}
		if (task.primaryFile.empty()) {
			if (copyBatchAborted) {
				skipped++;
				skippedAbortedDuplicateAliases++;
				if (task.sourceKind == DumpTaskSource::InputAssembler) {
					DX12FrameAnalysis::LogJsonFunc("IaBindingAliasSkipped",
						"\"call_index\":%llu,\"role\":\"%s\",\"view_gpu\":\"0x%llx\",\"view_bytes\":%llu,\"draw_gpu\":\"0x%llx\",\"draw_bytes\":%llu,\"dedupe_key\":\"%s\",\"note\":\"copy_batch_aborted\"",
						static_cast<unsigned long long>(task.iaBuffer.eventSerial),
						task.iaBuffer.role.c_str(),
						static_cast<unsigned long long>(task.iaBuffer.viewGpuVa),
						static_cast<unsigned long long>(task.iaBuffer.viewSize),
						static_cast<unsigned long long>(task.iaBuffer.drawGpuVa),
						static_cast<unsigned long long>(task.iaBuffer.drawSize),
						task.dedupeKey.c_str());
				}
				continue;
			}
			if (task.sourceKind == DumpTaskSource::InputAssembler) {
				DX12FrameAnalysis::LogJsonFunc("IaBindingAliasMissingCanonicalDump",
					"\"call_index\":%llu,\"role\":\"%s\",\"view_gpu\":\"0x%llx\",\"view_bytes\":%llu,\"draw_gpu\":\"0x%llx\",\"draw_bytes\":%llu,\"dedupe_key\":\"%s\",\"note\":\"canonical_dedupe_path_missing\"",
					static_cast<unsigned long long>(task.iaBuffer.eventSerial),
					task.iaBuffer.role.c_str(),
					static_cast<unsigned long long>(task.iaBuffer.viewGpuVa),
					static_cast<unsigned long long>(task.iaBuffer.viewSize),
					static_cast<unsigned long long>(task.iaBuffer.drawGpuVa),
					static_cast<unsigned long long>(task.iaBuffer.drawSize),
					task.dedupeKey.c_str());
			}
			failed++;
			continue;
		}

		linked++;
		if (DX12ResourceDump::IsComputeCbvSrvUavBufferTask(task))
			computeBindingFilesLinked++;
		if (task.skipNote)
			failed++;
		logFiles(task, task.skipNote ? "partial" : "linked", task.skipNote ? task.skipNote : "already_dumped");
	}

	for (const DumpTask &task : skippedTasks) {
		skipped++;
		if (DX12ResourceDump::IsComputeCbvSrvUavBufferTask(task))
			computeBindingFilesSkipped++;
		if (task.sourceKind == DumpTaskSource::Descriptor) {
			indexWriter.WriteIndexRow(nullptr, "skipped", task, task.binding.descriptor.resourceDesc,
				task.binding.descriptor.resourceOffset, task.binding.descriptor.viewSize,
				task.binding.descriptor.hasCurrentState ?
					static_cast<D3D12_RESOURCE_STATES>(task.binding.descriptor.currentState) :
					DX12ResourceStateTracker::InferDescriptorSourceState(task.binding),
				task.binding.descriptor.hasCurrentState, L"", L"",
				task.skipNote ? task.skipNote : "skipped");
		} else if (task.sourceKind == DumpTaskSource::InputAssembler) {
			DX12FrameAnalysis::LogJsonFunc("IaBindingSkipped",
				"\"call_index\":%llu,\"role\":\"%s\",\"view_gpu\":\"0x%llx\",\"view_bytes\":%llu,\"draw_gpu\":\"0x%llx\",\"draw_bytes\":%llu,\"fmt\":%u,\"stride\":%u,\"note\":\"%s\"",
				static_cast<unsigned long long>(task.iaBuffer.eventSerial),
				task.iaBuffer.role.c_str(),
				static_cast<unsigned long long>(task.iaBuffer.viewGpuVa),
				static_cast<unsigned long long>(task.iaBuffer.viewSize),
				static_cast<unsigned long long>(task.iaBuffer.drawGpuVa),
				static_cast<unsigned long long>(task.iaBuffer.drawSize),
				task.iaBuffer.format,
				task.iaBuffer.stride,
				task.skipNote ? task.skipNote : "skipped");
			continue;
		} else if (task.sourceKind == DumpTaskSource::Output) {
			indexWriter.WriteIndexRow(nullptr, "skipped", task, task.binding.descriptor.resourceDesc,
				task.binding.descriptor.resourceOffset, task.binding.descriptor.viewSize,
				task.binding.descriptor.hasCurrentState ?
					static_cast<D3D12_RESOURCE_STATES>(task.binding.descriptor.currentState) :
					DX12ResourceStateTracker::InferDescriptorSourceState(task.binding),
				task.binding.descriptor.hasCurrentState, L"", L"",
				task.skipNote ? task.skipNote : "skipped");
		} else if (task.sourceKind == DumpTaskSource::Resource) {
			const UINT64 skippedOffset = task.copyBytes ? task.sourceOffset : task.binding.descriptor.resourceOffset;
			const UINT64 skippedBytes = task.copyBytes ? task.copyBytes : task.binding.descriptor.viewSize;
			const D3D12_RESOURCE_STATES skippedState = task.stateKnown ?
				task.sourceState :
				(task.binding.descriptor.hasCurrentState ?
					static_cast<D3D12_RESOURCE_STATES>(task.binding.descriptor.currentState) :
					DX12ResourceStateTracker::InferDescriptorSourceState(task.binding));
			const bool skippedStateKnown = task.stateKnown || task.binding.descriptor.hasCurrentState;
			indexWriter.WriteIndexRow(nullptr, "skipped", task, task.binding.descriptor.resourceDesc,
				skippedOffset, skippedBytes, skippedState, skippedStateKnown, L"", L"",
				task.skipNote ? task.skipNote : "skipped");
		}
	}

	DX12ResourceDumpPrepare::ReleaseTasks(&tasks);
	DX12ResourceDumpPrepare::ReleaseTasks(&skippedTasks);
	device->Release();
	queue->Release();

	DX12FrameAnalysis::LogJsonFunc("ResourceDumpComputeBindingFiles",
		"\"buffer_bindings\":%u,\"dumped\":%u,\"linked\":%u,\"skipped\":%u,\"failed\":%u,\"file_rows\":%u",
		computeBufferBindingCandidates,
		computeBindingFilesDumped,
		computeBindingFilesLinked,
		computeBindingFilesSkipped,
		computeBindingFilesFailed,
		computeBindingFilesDumped + computeBindingFilesLinked);
	// The legacy metadata-only fields stay zero in the resource-file summary.
	DX12FrameAnalysis::LogJsonFunc("ResourceSummary",
		"\"textures\":%u,\"buffers\":%u,\"linked\":%u,\"skipped\":%u,\"duplicates\":%u,\"failed\":%u,\"readbackBytes\":%llu,\"bindings\":%zu,\"ia\":%zu,\"outputs\":%zu,\"candidate_cbv\":%u,\"candidate_srv\":%u,\"candidate_uav\":%u,\"candidate_rtv\":%u,\"candidate_dsv\":%u,\"candidate_textures\":%u,\"compute_bindings\":%u,\"compute_buffer_bindings\":%u,\"compute_cbv_buffer_bindings\":%u,\"compute_srv_buffer_bindings\":%u,\"compute_uav_buffer_bindings\":%u,\"compute_binding_file_rows\":%u,\"metadata_texture_candidates\":%u,\"metadata_buffer_candidates\":%u,\"metadata_cbv_buffer_candidates\":%u,\"metadata_srv_buffer_candidates\":%u,\"metadata_uav_buffer_candidates\":%u,\"metadata_prepare_failed\":%u,\"metadata_buffer_copies_queued\":%u,\"metadata_buffer_copy_bytes_queued\":%llu,\"metadata_buffer_copy_budget_skipped\":%u,\"metadata_missing_resource\":%u,\"metadata_missing_resource_desc\":%u,\"metadata_unsupported_kind_or_dimension\":%u,\"untracked_descriptor_slots\":%u,\"untracked_compute_uav_slots\":%u,\"skipped_discovery_duplicate_aliases\":%u,\"skipped_aborted_duplicate_aliases\":%u",
		dumpedTextures, dumpedBuffers, linked, skipped, duplicates, failed,
		static_cast<unsigned long long>(frameReadbackBytes),
		bindings.size(), iaBuffers.size(), outputBindings.size(),
		candidateCbv, candidateSrv, candidateUav, candidateRtv, candidateDsv,
		candidateTextures,
		computeBindingCandidates, computeBufferBindingCandidates,
		computeCbvBufferCandidates, computeSrvBufferCandidates,
		computeUavBufferCandidates, computeBindingFilesDumped + computeBindingFilesLinked,
		0u, 0u,
		0u, 0u,
		0u, 0u,
		0u,
		0ull,
		0u,
		0u, 0u,
		0u,
		untrackedDescriptorSlots, untrackedComputeUavSlots,
		skippedDiscoveryDuplicates, skippedAbortedDuplicateAliases);
	failed += indexWriter.failedDescriptions;
	result.written = static_cast<size_t>(dumpedTextures) + dumpedBuffers + linked + indexWriter.writtenDescriptions;
	result.skipped = skipped;
	result.failed = failed;
	WriteCpuUploads(dir, captureId, result);
	result.ok = result.failed == 0;
	result.reason = result.ok ? "" : "resource_failures";
	return result;
}


};
