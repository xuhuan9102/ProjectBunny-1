static void TestResourceMapLifetime(ID3D12Device *device)
{
	using Tracker = DX12ResourceTrackerHookRuntime;
	const auto upload = Buffer(device, D3D12_HEAP_TYPE_UPLOAD);
	auto *resource = upload.Get();
	const D3D12_RANGE empty{}, written{0, sizeof(UINT)};
	const auto caller = GetModuleHandleW(nullptr);
	const auto generation = [&] { return DX12GetBufferContentGenerationForResource(resource); };
	const auto inaccessible = VirtualAlloc(nullptr, 4096, MEM_RESERVE | MEM_COMMIT, PAGE_NOACCESS);
	Require(inaccessible != nullptr, "allocate inaccessible source memory");
	std::vector<uint8_t> snapshot;
	Require(!DX12SnapshotMappedBytes(snapshot, inaccessible, 16), "a failed mapped read is handled before cache publication");
	VirtualFree(inaccessible, 0, MEM_RELEASE);
	const auto map = [&](UINT value) {
		void *data = nullptr;
		Check(Tracker::WrappedResourceMap(resource, 0, &empty, &data));
		memcpy(data, &value, sizeof(value));
	};
	const auto unmap = [&](const D3D12_RANGE &range) {
		Tracker::WrappedResourceUnmap(resource, 0, &range, upload->GetDesc().Width, caller);
	};

	RegisterCpuMappableResource(resource);
	const auto initial = generation();
	map(1);
	map(2);
	unmap(empty);
	Require(generation() == initial, "an empty nested Unmap must not publish buffer content");
	unmap(written);
	Require(generation() != initial, "the outer mapping survives a nested Map and publishes its written range");
	DX12InvalidateBufferContent(resource);

	// Unmapping a nested native mapping on another thread must not consume
	// this thread's capture. Keep both native calls balanced.
	const auto untouched = generation();
	map(5);
	void *second = nullptr;
	Check(resource->Map(0, &empty, &second));
	std::thread unmapOther([&] { unmap(written); });
	unmapOther.join();
	Require(generation() == untouched, "an unpaired thread must not publish another thread's mapping");
	unmap(written);
	Require(generation() != untouched, "the mapping is still available to its original thread");
	DX12InvalidateBufferContent(resource);

	// Keep the native allocation mapped and alive so an address reuse is
	// deterministic and a failing implementation cannot read freed memory.
	for (const bool crossThread : {false, true}) {
		const auto before = generation();
		map(3);
		if (crossThread) {
			std::thread retire([&] { UnregisterCpuMappableResource(nullptr, resource); });
			retire.join();
		} else {
			UnregisterCpuMappableResource(resource, nullptr);
		}
		RegisterCpuMappableResource(resource);
		unmap(written);
		Require(generation() == before, "a new registration cannot inherit the previous allocation's CPU mapping");
		map(4);
		unmap(written);
		Require(generation() != before, "a new mapping at the recycled address still publishes content");
		DX12InvalidateBufferContent(resource);
	}
	UnregisterCpuMappableResource(resource, nullptr);
}
