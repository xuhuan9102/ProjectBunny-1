static void TestStaticBufferUpload(ID3D12Device *device, bool hardware)
{
	constexpr UINT64 mib = 1024 * 1024;
	static_assert(DX12LocalBufferFitsBudget(1024 * mib, 752 * mib, 16 * mib));
	static_assert(!DX12LocalBufferFitsBudget(1024 * mib, 753 * mib, 16 * mib));
	static_assert(!DX12LocalBufferFitsBudget(8192 * mib, 7500 * mib, mib));
	static_assert(!DX12LocalBufferFitsBudget(0, 0, 1));
	static_assert(!DX12LocalBufferFitsBudget(1024, UINT64_MAX, 1));
	static_assert(!DX12LocalBufferFitsBudget(4096 * mib, 1, UINT64_MAX));
	const auto name = "static-buffer-" + std::to_string(GetCurrentProcessId());
	const auto ini = std::filesystem::current_path() / (name + ".ini");
	const auto data = std::filesystem::current_path() / (name + ".buf");
	const auto load = [&](UINT value, bool preload) {
		const std::array<UINT, 4> words{value, 2, 3, 4};
		std::ofstream(data, std::ios::binary).write(reinterpret_cast<const char *>(words.data()), sizeof(words));
		std::ofstream(ini) << "[Rendering]\npreload_mod_resources=" << preload
			<< "\n[ResourceLocal]\ntype=Buffer\nstride=4\ngpu_local=1\nfilename=" << name << ".buf\n"
			<< "[ResourceUpload]\ntype=Buffer\nstride=4\nfilename=" << name << ".buf\n";
		Require(DX12ModRuntimeLoad(ini.c_str(), nullptr, nullptr, nullptr, DX12ModLoadReason::UserReload,
			nullptr, device), "load immutable file-backed buffers");
		DX12ModRefreshRuntimeStateAfterReload();
		auto cpu = EnsureLoadedResourceForPreSkin(device, L"ResourceUpload");
		auto gpu = EnsureLoadedResourceForPreSkin(device, L"ResourceLocal");
		Require(cpu && gpu && cpu->ReadOnlyGpuBuffer() == cpu->resource, "ordinary resources keep their upload allocation");
		D3D12_HEAP_PROPERTIES heap{};
		D3D12_HEAP_FLAGS flags{};
		Check(gpu->ReadOnlyGpuBuffer()->GetHeapProperties(&heap, &flags));
		if (hardware)
			Require(heap.Type == D3D12_HEAP_TYPE_DEFAULT && gpu->ReadOnlyGpuBuffer() != gpu->resource,
				"hardware fixture needs local budget to exercise the DEFAULT copy");
		else
			Require(heap.Type == D3D12_HEAP_TYPE_UPLOAD, "software device falls back to the upload allocation");
		Check(gpu->resource->GetHeapProperties(&heap, &flags));
		Require(heap.Type == D3D12_HEAP_TYPE_UPLOAD, "the logical resource stays readable by the CPU");
		DX12IaResourceViewSnapshot ia;
		SnapshotIaResourceViewForCommandList(L"ResourceLocal", &ia);
		DX12LoadedSrvView srv;
		Require(ia.resource == gpu->ReadOnlyGpuBuffer() && ia.byteWidth == sizeof(words) &&
			EnsureResourceSrvLocked(device, gpu.Get(), 4, 0, DXGI_FORMAT_UNKNOWN, &srv) &&
			srv.resource.Get() == ia.resource, "IA and structured SRV select the same immutable buffer");
		Require(EnsureResourceSrvLocked(device, gpu.Get(), 4, 32, DXGI_FORMAT_UNKNOWN, &srv) &&
			srv.resource.Get() != ia.resource && srv.resource->GetDesc().Width == 32,
			"a padded view keeps its independent zero-extended allocation");
		return gpu;
	};
	auto previous = load(17, false);
	auto latest = load(42, true);
	Require(previous->ReadOnlyGpuBuffer() != latest->ReadOnlyGpuBuffer(), "reload owns a distinct file generation");
	const auto readback = Buffer(device, D3D12_HEAP_TYPE_READBACK, 32);
	List recording(device, D3D12_COMMAND_LIST_TYPE_DIRECT);
	recording.list->CopyBufferRegion(readback.Get(), 0, previous->ReadOnlyGpuBuffer(), 0, 16);
	recording.list->CopyBufferRegion(readback.Get(), 16, latest->ReadOnlyGpuBuffer(), 0, 16);
	Check(recording.list->Close());
	const auto queue = Queue(device, D3D12_COMMAND_LIST_TYPE_DIRECT);
	DX12UploadChannelWaitOnQueue(queue.Get());
	recording.Submit(queue.Get());
	Drain(device, queue.Get());
	void *bytes = nullptr;
	const D3D12_RANGE read{0, 32}, noWrite{};
	Check(readback->Map(0, &read, &bytes));
	const std::array<UINT, 8> expected{17, 2, 3, 4, 42, 2, 3, 4};
	Require(!memcmp(bytes, expected.data(), sizeof(expected)), "both generations preserve every byte after the upload fence");
	readback->Unmap(0, &noWrite);
	std::filesystem::remove(data);
	std::filesystem::remove(ini);
}
