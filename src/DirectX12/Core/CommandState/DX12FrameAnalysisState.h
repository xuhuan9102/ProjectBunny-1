#pragma once

// Frame-analysis runtime state (capture, marking, selection).
// Split out of Core/DX12CommandState.h; include that umbrella header from existing code.
#include "../DX12Diagnostics.h"
#include "../Models/DX12BindingModels.h"
#include "../Models/DX12PsoModels.h"
#include <array>
#include <cstring>
#include <iterator>
#include <new>
#include <unordered_map>
#include <wrl/client.h>

struct DX12CommandBufferReadback;

struct DX12FrameUpload
{
	const void *commandList = nullptr;
	const void *source = nullptr;
	const void *destination = nullptr;
	UINT64 sourceOffset = 0;
	UINT64 destinationOffset = 0;
	UINT64 destinationGpuVa = 0;
	UINT subresource = 0;
	D3D12_RESOURCE_DESC surface{};
	UINT rows = 0;
	UINT rowPitch = 0;
	UINT rowBytes = 0;
	std::vector<uint8_t> bytes;
};

struct DX12FrameUploadSource
{
	UINT64 offset = 0;
	std::vector<uint8_t> bytes;
};

struct DX12CpuFrameRoot
{
	UINT64 address = 0;
	UINT slot = 0;
	D3D12_ROOT_PARAMETER_TYPE type{};
};

struct DX12CpuFrameCall
{
	UINT64 serial = 0;
	UINT64 resourceIdentityLimit = 0;
	ID3D12GraphicsCommandList *list = nullptr;
	ID3D12CommandQueue *submittedQueue = nullptr;
	ID3D12PipelineState *pipeline = nullptr;
	ID3D12RootSignature *rootSignature = nullptr;
	DX12PsoShaderInfo shaderInfo;
	D3D12_DRAW_INDEXED_ARGUMENTS draw{};
	D3D12_DISPATCH_ARGUMENTS dispatch{};
	D3D12_PRIMITIVE_TOPOLOGY topology = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
	std::array<D3D12_VERTEX_BUFFER_VIEW, D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT> vb{};
	std::vector<DX12CpuFrameRoot> roots;
	std::vector<RootConstantsState> inlineConstants;
	D3D12_INDEX_BUFFER_VIEW ib{};
	UINT64 huntDrawHash = 0;
	UINT32 browseIbHash = 0;
	bool indexed = false;
	bool compute = false;
};

using DX12CpuSubmissionQueues = std::unordered_map<ID3D12CommandQueue *, Microsoft::WRL::ComPtr<ID3D12CommandQueue>>;

struct DX12RecordedCpuFrame
{
	std::vector<DX12CpuFrameCall> calls;
	DX12CpuSubmissionQueues queues;
};

class DX12FrameAnalysisState
{
public:
	inline static SRWLOCK lock = SRWLOCK_INIT;
	inline static bool active = false;
	inline static bool captureRequested = false;
	inline static bool capturing = false;
	inline static bool dumpPending = false;
	inline static UINT captureFramesRemaining = 0;
	inline static std::atomic<LONG> fastStateFlags{ 0 };
	inline static std::atomic<UINT64> fastCapturingSession{0};
	inline static wchar_t path[MAX_PATH] = {};
	inline static FILE *log = nullptr;
	inline static unsigned long long lineNo = 0;
	inline static UINT64 captureId = 0;
	inline static UINT64 commandDumpNumber = 0;
	inline static std::vector<std::shared_ptr<DX12CommandBufferReadback>> commandReadbacks;
	inline static UINT64 commandReadbackBytes = 0;
	enum class Mode { Bindings, Uploads, DrawMetadata };
	inline static Mode mode = Mode::Bindings;
	inline static std::atomic<const void *> uploadTarget{nullptr};
	inline static std::vector<DX12FrameUpload> uploads;
	inline static std::unordered_map<const void *, std::vector<DX12FrameUploadSource>> uploadSources;
	inline static UINT64 uploadSourceBytes = 0;
	inline static UINT64 uploadBytes = 0;
	inline static UINT64 skippedUploads = 0;
	inline static std::unordered_map<ID3D12GraphicsCommandList *, std::vector<DX12CpuFrameCall>> cpuRecordings;
	inline static std::vector<DX12CpuFrameCall> cpuSubmittedCalls;
	inline static DX12CpuSubmissionQueues cpuSubmissionQueues;
	inline static UINT64 cpuCallSerial = 0;
	inline static UINT cpuEmptyPresents = 0;
	static constexpr UINT64 UploadBudget = 256ull << 20;
	inline static constexpr UINT CaptureFramesPerDump = 1;
	static constexpr LONG FLAG_ACTIVE = 1 << 0;
	static constexpr LONG FLAG_CAPTURE_REQUESTED = 1 << 1;
	static constexpr LONG FLAG_CAPTURING = 1 << 2;
	static constexpr LONG FLAG_CPU_ONLY = 1 << 3;
	static constexpr LONG FLAG_UPLOADS = 1 << 4;
	static constexpr LONG FLAG_EXPORTING = 1 << 5;

	static void PublishFastStateLocked()
	{
		LONG flags = 0;
		if (active)
			flags |= FLAG_ACTIVE;
		if (captureRequested)
			flags |= FLAG_CAPTURE_REQUESTED;
		if (capturing)
			flags |= FLAG_CAPTURING;
		if (active && mode != Mode::Bindings)
			flags |= FLAG_CPU_ONLY;
		if (capturing && mode != Mode::DrawMetadata)
			flags |= FLAG_UPLOADS;
		if (dumpPending && mode != Mode::Bindings)
			flags |= FLAG_EXPORTING;
		fastCapturingSession.store(capturing ? captureId : 0, std::memory_order_release);
		fastStateFlags.store(flags, std::memory_order_release);
	}

	static LONG GetFastFlags()
	{
		return fastStateFlags.load(std::memory_order_acquire);
	}

	static UINT64 CapturingSessionFast()
	{
		return fastCapturingSession.load(std::memory_order_acquire);
	}

	static bool Begin(Mode captureMode = Mode::Bindings, const void *target = nullptr)
	{
		wchar_t modulePath[MAX_PATH];
		wchar_t subdir[MAX_PATH];
		__time64_t now;
		struct tm localTime;

		if (!GetModuleFileNameW(DX12RuntimeState::GetModule(), modulePath, ARRAYSIZE(modulePath)))
			return false;
		PathRemoveFileSpecW(modulePath);

		_time64(&now);
		if (_localtime64_s(&localTime, &now) != 0)
			return false;
		wcsftime(subdir, ARRAYSIZE(subdir), L"FrameAnalysis-%Y-%m-%d-%H%M%S", &localTime);
		PathAppendW(modulePath, subdir);
		return BeginAtDirectory(modulePath, captureMode, target);
	}

#ifdef PROJECTBUNNY_DX12_AUDIT
	static bool BeginAtDirectoryForAudit(const wchar_t *directory, Mode captureMode = Mode::Bindings, const void *target = nullptr)
	{
		return BeginAtDirectory(directory, captureMode, target);
	}
#endif

private:
	static bool BeginAtDirectory(const wchar_t *modulePath, Mode captureMode, const void *target)
	{
		if (!CreateDirectoryW(modulePath, nullptr)) {
			DWORD error = GetLastError();
			DX12_LOG_TEXT(
				"Error creating frame analysis directory: %lu path=%S\n", error, modulePath);
			return false;
		}

		DX12CpuSubmissionQueues previousQueues;
		AcquireSRWLockExclusive(&lock);
		CloseLogLocked();
		wcsncpy_s(path, modulePath, _TRUNCATE);
		lineNo = 0;
		++captureId;
		commandDumpNumber = 0;
		commandReadbacks.clear();
		commandReadbackBytes = 0;
		mode = captureMode;
		cpuRecordings.clear();
		cpuSubmittedCalls.clear();
		previousQueues.swap(cpuSubmissionQueues);
		cpuCallSerial = 0;
		cpuEmptyPresents = 0;
		uploadTarget.store(target, std::memory_order_relaxed);
		uploads.clear();
		uploadSources.clear();
		uploadSourceBytes = 0;
		uploadBytes = skippedUploads = 0;
		active = true;
		captureRequested = false;
		capturing = false;
		dumpPending = false;
		captureFramesRemaining = 0;
		PublishFastStateLocked();
		ReleaseSRWLockExclusive(&lock);

		DX12_LOG_TEXT("Frame analysis directory: %S\n", modulePath);
		return true;
	}

public:
	static void End(UINT64 session = 0)
	{
		DX12CpuSubmissionQueues previousQueues;
		AcquireSRWLockExclusive(&lock);
		if (session && session != captureId) {
			ReleaseSRWLockExclusive(&lock);
			return;
		}
		commandReadbacks.clear();
		cpuRecordings.clear();
		cpuSubmittedCalls.clear();
		previousQueues.swap(cpuSubmissionQueues);
		uploads.clear();
		uploadSources.clear();
		uploadSourceBytes = 0;
		active = false;
		captureRequested = false;
		capturing = false;
		dumpPending = false;
		captureFramesRemaining = 0;
		PublishFastStateLocked();
		CloseLogLocked();
		ReleaseSRWLockExclusive(&lock);
	}

	static void RequestCapture()
	{
		AcquireSRWLockExclusive(&lock);
		if (active && !capturing && !dumpPending) {
			captureRequested = true;
			PublishFastStateLocked();
		}
		ReleaseSRWLockExclusive(&lock);
	}

	static void BeginCapture()
	{
		AcquireSRWLockExclusive(&lock);
		if (active && captureRequested && !capturing && !dumpPending) {
			captureRequested = false;
			capturing = true;
			captureFramesRemaining = CaptureFramesPerDump;
			PublishFastStateLocked();
		}
		ReleaseSRWLockExclusive(&lock);
	}

	static UINT64 EndCapture(UINT64 expected = 0)
	{
		// Fast gate: capture is inactive in the overwhelmingly common case, and
		// the locked path below would otherwise be an unconditional exclusive
		// lock on the per-Present boundary. The flag is published under the
		// same lock, so a zero read means the locked body would return false.
		if (!(GetFastFlags() & FLAG_ACTIVE))
			return false;
		AcquireSRWLockExclusive(&lock);
		if (active && capturing && (!expected || expected == captureId)) {
			if (captureFramesRemaining > 1) {
				captureFramesRemaining--;
				ReleaseSRWLockExclusive(&lock);
				return false;
			}
			capturing = false;
			dumpPending = true;
			captureFramesRemaining = 0;
			PublishFastStateLocked();
			const UINT64 session = captureId;
			ReleaseSRWLockExclusive(&lock);
			return session;
		}
		ReleaseSRWLockExclusive(&lock);
		return false;
	}

	static UINT64 CapturingSession()
	{
		if (!IsCapturing())
			return 0;
		AcquireSRWLockShared(&lock);
		const UINT64 session = capturing ? captureId : 0;
		ReleaseSRWLockShared(&lock);
		return session;
	}

	static bool IsCurrent(UINT64 session)
	{
		AcquireSRWLockShared(&lock);
		const bool current = active && session == captureId;
		ReleaseSRWLockShared(&lock);
		return current;
	}

	static bool IsActive()
	{
		return (GetFastFlags() & FLAG_ACTIVE) != 0;
	}

	static bool IsCaptureRequested()
	{
		return (GetFastFlags() & FLAG_CAPTURE_REQUESTED) != 0;
	}

	static bool IsCapturing()
	{
		return (GetFastFlags() & FLAG_CAPTURING) != 0;
	}

	static bool IsCpuOnly() { return (GetFastFlags() & FLAG_CPU_ONLY) != 0; }
	static bool CapturesCpuFrame() { return (GetFastFlags() & (FLAG_CAPTURING | FLAG_CPU_ONLY)) == (FLAG_CAPTURING | FLAG_CPU_ONLY); }
	static bool WaitForCpuDraws(UINT64 session)
	{
		AcquireSRWLockExclusive(&lock);
		const bool wait = session == captureId && cpuSubmittedCalls.empty() && ++cpuEmptyPresents < 8;
		ReleaseSRWLockExclusive(&lock);
		return wait;
	}
	static void RecordCpuCall(UINT64 session, DX12CpuFrameCall call)
	{
		AcquireSRWLockExclusive(&lock);
		if (capturing && mode != Mode::Bindings && session == captureId && cpuCallSerial < 8192) {
			call.serial = ++cpuCallSerial;
			try { cpuRecordings[call.list].push_back(std::move(call)); }
			catch (const std::bad_alloc &) {}
		}
		ReleaseSRWLockExclusive(&lock);
	}
	static void ResetCpuRecording(ID3D12GraphicsCommandList *list)
	{
		AcquireSRWLockExclusive(&lock);
		cpuRecordings.erase(list);
		ReleaseSRWLockExclusive(&lock);
	}
	static void RetainCpuSubmissionQueue(ID3D12CommandQueue *queue)
	{
		if (!queue || !CapturesCpuFrame() || !CapturesUploads() || !MatchesUploadTarget(nullptr))
			return;
		const UINT64 session = CapturingSessionFast();
		AcquireSRWLockShared(&lock);
		const bool retained = cpuSubmissionQueues.contains(queue);
		ReleaseSRWLockShared(&lock);
		if (retained || !session || queue->GetDesc().Type != D3D12_COMMAND_LIST_TYPE_DIRECT)
			return;
		Microsoft::WRL::ComPtr<ID3D12CommandQueue> reference(queue);
		AcquireSRWLockExclusive(&lock);
		if (capturing && captureId == session && mode == Mode::Uploads) {
			try { cpuSubmissionQueues.try_emplace(queue, std::move(reference)); }
			catch (const std::bad_alloc &) {}
		}
		ReleaseSRWLockExclusive(&lock);
	}
	static void SubmitCpuRecording(ID3D12GraphicsCommandList *list, ID3D12CommandQueue *queue)
	{
		AcquireSRWLockExclusive(&lock);
		if (capturing && mode != Mode::Bindings) {
			if (auto found = cpuRecordings.find(list); found != cpuRecordings.end()) {
				for (auto &call : found->second)
					call.submittedQueue = queue;
				try {
					cpuSubmittedCalls.insert(cpuSubmittedCalls.end(), std::make_move_iterator(found->second.begin()),
						std::make_move_iterator(found->second.end()));
				} catch (const std::bad_alloc &) {}
				cpuRecordings.erase(found);
			}
		}
		ReleaseSRWLockExclusive(&lock);
	}
	static DX12RecordedCpuFrame TakeCpuFrame(UINT64 session)
	{
		DX12RecordedCpuFrame result;
		AcquireSRWLockExclusive(&lock);
		if (dumpPending && captureId == session) {
			result.calls.swap(cpuSubmittedCalls);
			result.queues.swap(cpuSubmissionQueues);
		}
		ReleaseSRWLockExclusive(&lock);
		return result;
	}
	static bool IsExportingCpuFrame() { return (GetFastFlags() & FLAG_EXPORTING) != 0; }
	static bool CapturesUploads() { return (GetFastFlags() & FLAG_UPLOADS) != 0; }
	static bool MatchesUploadTarget(const void *resource)
	{
		const auto *target = uploadTarget.load(std::memory_order_relaxed);
		return !target || target == resource;
	}

	static void ForgetUploadSource(const void *resource)
	{
		if (!CapturesUploads())
			return;
		AcquireSRWLockExclusive(&lock);
		if (auto found = uploadSources.find(resource); found != uploadSources.end()) {
			for (const auto &source : found->second)
				uploadSourceBytes -= source.bytes.size();
			uploadSources.erase(found);
		}
		ReleaseSRWLockExclusive(&lock);
	}

	static void RememberUploadSource(UINT64 session, const void *resource, UINT64 offset, std::vector<uint8_t> bytes)
	{
		AcquireSRWLockExclusive(&lock);
		if (capturing && mode != Mode::DrawMetadata && session == captureId) {
			try {
				auto &sources = uploadSources[resource];
				const UINT64 end = offset + bytes.size();
				std::erase_if(sources, [&](const DX12FrameUploadSource &source) {
					if (source.offset >= end || source.offset + source.bytes.size() <= offset)
						return false;
					uploadSourceBytes -= source.bytes.size();
					return true;
				});
				if (bytes.size() <= UploadBudget - uploadSourceBytes) {
					sources.push_back({offset, std::move(bytes)});
					uploadSourceBytes += sources.back().bytes.size();
				}
			} catch (const std::bad_alloc &) {
				// A missing source becomes a skipped upload, never a driver read.
			}
		}
		ReleaseSRWLockExclusive(&lock);
	}

	static bool ReadUploadSource(UINT64 session, const void *resource, UINT64 offset, std::vector<uint8_t> &bytes)
	{
		bool copied = false;
		AcquireSRWLockShared(&lock);
		if (capturing && session == captureId) {
			if (auto found = uploadSources.find(resource); found != uploadSources.end()) {
				for (const auto &source : found->second) {
					if (offset < source.offset || offset - source.offset > source.bytes.size() ||
						bytes.size() > source.bytes.size() - (offset - source.offset))
						continue;
					memcpy(bytes.data(), source.bytes.data() + (offset - source.offset), bytes.size());
					copied = true;
					break;
				}
			}
		}
		ReleaseSRWLockShared(&lock);
		return copied;
	}

	static UINT64 ReserveUpload(const void *target, UINT64 bytes)
	{
		AcquireSRWLockExclusive(&lock);
		UINT64 session = 0;
		if (capturing && mode != Mode::DrawMetadata && MatchesUploadTarget(target)) {
			if (bytes && bytes <= UploadBudget - uploadBytes && uploads.size() < 8192) {
				uploadBytes += bytes;
				session = captureId;
			} else {
				++skippedUploads;
			}
		}
		ReleaseSRWLockExclusive(&lock);
		return session;
	}

	static void FinishUpload(UINT64 session, UINT64 reserved, DX12FrameUpload upload)
	{
		AcquireSRWLockExclusive(&lock);
		if (capturing && session == captureId) {
			if (upload.bytes.empty()) {
				uploadBytes -= reserved;
				++skippedUploads;
			} else {
				try {
					uploads.push_back(std::move(upload));
				} catch (const std::bad_alloc &) {
					uploadBytes -= reserved;
					++skippedUploads;
				}
			}
		}
		ReleaseSRWLockExclusive(&lock);
	}

	static std::vector<DX12FrameUpload> TakeUploads(UINT64 session, UINT64 &skipped)
	{
		std::vector<DX12FrameUpload> result;
		skipped = 0;
		AcquireSRWLockExclusive(&lock);
		if (dumpPending && captureId == session) {
			result.swap(uploads);
			skipped = skippedUploads;
		}
		ReleaseSRWLockExclusive(&lock);
		return result;
	}

	// A draw must not be forwarded past the interpreter while a capture is
	// either running or already requested but not yet started. Both bits come
	// from the same published word, so testing them together is one load
	// instead of one load per query on the per-draw path.
	static bool CapturesDraws()
	{
		return (GetFastFlags() &
			(FLAG_CAPTURING | FLAG_CAPTURE_REQUESTED)) != 0;
	}

	// Pin the directory and allocate the occurrence number together. A concurrent
	// End or a new F8 session cannot redirect an in-flight command to another capture.
	static bool ReserveCommandDump(wchar_t (&directory)[MAX_PATH], UINT64 &number, UINT64 &session)
	{
		if (!IsCapturing())
			return false;
		AcquireSRWLockExclusive(&lock);
		const bool ready = capturing && path[0];
		if (ready) {
			wcscpy_s(directory, path);
			number = ++commandDumpNumber;
			session = captureId;
		}
		ReleaseSRWLockExclusive(&lock);
		return ready;
	}

	static const char *RegisterCommandReadback(UINT64 session, UINT64 bytes, const std::shared_ptr<DX12CommandBufferReadback> &job)
	{
		const char *reason = nullptr;
		AcquireSRWLockExclusive(&lock);
		if (!capturing || session != captureId)
			reason = "capture_ended";
		else if (!bytes || bytes > (64ull << 20) || bytes > (256ull << 20) - commandReadbackBytes)
			reason = "readback_budget";
		else {
			commandReadbacks.push_back(job);
			commandReadbackBytes += bytes;
		}
		ReleaseSRWLockExclusive(&lock);
		return reason;
	}

	static std::vector<std::shared_ptr<DX12CommandBufferReadback>> TakeCommandReadbacks(UINT64 session)
	{
		std::vector<std::shared_ptr<DX12CommandBufferReadback>> jobs;
		AcquireSRWLockExclusive(&lock);
		if (active && dumpPending && captureId == session)
			jobs.swap(commandReadbacks);
		ReleaseSRWLockExclusive(&lock);
		return jobs;
	}

	static bool GetPath(wchar_t *outPath, size_t pathCount, UINT64 *session = nullptr)
	{
		if (!outPath || pathCount == 0)
			return false;

		AcquireSRWLockShared(&lock);
		bool ok = path[0] != 0;
		if (session)
			*session = captureId;
		if (ok)
			wcsncpy_s(outPath, pathCount, path, _TRUNCATE);
		ReleaseSRWLockShared(&lock);
		return ok;
	}

	static bool OpenLogLocked()
	{
		wchar_t filename[MAX_PATH];

		if (log)
			return true;
		if (!active || !path[0])
			return false;

		swprintf_s(filename, L"%s\\log.jsonl", path);
		log = _wfsopen(filename, L"w", _SH_DENYNO);
		if (!log) {
			DX12_LOG_TEXT("Error opening frame analysis log: %S\n", filename);
			return false;
		}
		if (mode != Mode::Bindings)
			setvbuf(log, nullptr, _IOFBF, 64 * 1024);

		fprintf(log,
			"{\"index\":0,\"func\":\"Header\",\"schema\":\"dx12-fa-log/3\",\"present_count_at_start\":%ld}\n",
			DX12RuntimeState::GetPresentCount());
		return true;
	}

	static void CloseLogLocked()
	{
		if (log) {
			fclose(log);
			log = nullptr;
		}
	}

	static void LogJsonFields(const char *fields, const wchar_t *expectedDirectory = nullptr, UINT64 session = 0)
	{
		AcquireSRWLockExclusive(&lock);
		if (!active || (session && session != captureId) || (expectedDirectory && wcscmp(expectedDirectory, path)) || !OpenLogLocked()) {
			ReleaseSRWLockExclusive(&lock);
			return;
		}

		fprintf(log, "{\"index\":%llu,%s}\n", ++lineNo,
			fields ? fields : "\"func\":\"Unknown\"");
		if (mode == Mode::Bindings)
			fflush(log);
		ReleaseSRWLockExclusive(&lock);
	}
};


bool DX12ShaderDumpIsCapturingFrame();
bool DX12ShaderDumpIsCaptureRequested();
bool DX12ShaderDumpIsBusy();
bool DX12HuntIsEnabled();
bool DX12HuntNeedsHotPath();
bool DX12ModHasActiveShaderOverrides();
bool DX12ModNeedsPresentReplacement();
bool DX12ModPresentReplacementPendingForCurrentPresent();
bool DX12ModNeedsPreSkinningUavProbe();
bool DX12ModNeedsPreSkinningBindingTracking();
bool DX12ModNeedsShaderDescriptorTracking();
UINT64 DX12ModGetReloadGenerationFast();
bool DX12ModHasPotentialIaTextureOverrideTargetByCount(
	bool indexBuffer,
	uint32_t vertexSlot,
	uint32_t vertexCount,
	uint32_t indexCount);
bool DX12ModHasPotentialHashedIaTextureOverrideTargetByCount(
	bool indexBuffer,
	uint32_t vertexSlot,
	uint32_t vertexCount,
	uint32_t indexCount);
