#pragma once

#include <d3d12.h>
#include <wrl/client.h>
#include <array>
#include <atomic>
#include <cstring>
#include <mutex>
#include <new>
#include <span>
#include <vector>

class DX12ResidentParameterPage final : public IUnknown
{
public:
	bool Initialize(ID3D12Device *device, size_t words)
	{
		D3D12_HEAP_PROPERTIES heap{};
		heap.Type = D3D12_HEAP_TYPE_UPLOAD;
		D3D12_RESOURCE_DESC desc{};
		desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		desc.Width = words * sizeof(float);
		desc.Height = 1;
		desc.DepthOrArraySize = 1;
		desc.MipLevels = 1;
		desc.SampleDesc.Count = 1;
		desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
			D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&resource))))
			return false;
		D3D12_RANGE noRead{};
		void *data = nullptr;
		if (FAILED(resource->Map(0, &noRead, &data)))
			return false;
		mapped = static_cast<float *>(data);
		contents.resize(words);
		return true;
	}

	HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void **object) override
	{
		if (!object)
			return E_POINTER;
		*object = nullptr;
		if (!IsEqualIID(iid, __uuidof(IUnknown)))
			return E_NOINTERFACE;
		*object = static_cast<IUnknown *>(this);
		AddRef();
		return S_OK;
	}
	ULONG STDMETHODCALLTYPE AddRef() override { return ++references; }
	ULONG STDMETHODCALLTYPE Release() override
	{
		const ULONG remaining = --references;
		if (!remaining)
			delete this;
		return remaining;
	}
	bool CanReuse() const
	{
		return references.load(std::memory_order_acquire) == 1 && !pinned.load(std::memory_order_relaxed);
	}
	void Pin() { pinned.store(true, std::memory_order_relaxed); }

	~DX12ResidentParameterPage()
	{
		if (mapped)
			resource->Unmap(0, nullptr);
	}

	bool Equals(std::span<const float> values) const
	{
		return initialized && values.size() == contents.size() &&
			std::memcmp(contents.data(), values.data(), values.size_bytes()) == 0;
	}

	void Write(std::span<const float> values)
	{
		for (size_t word = 0; word < values.size(); ++word) {
			if (!initialized || std::memcmp(&contents[word], &values[word], sizeof(float)) != 0) {
				std::memcpy(&contents[word], &values[word], sizeof(float));
				std::memcpy(&mapped[word], &values[word], sizeof(float));
			}
		}
		initialized = true;
	}

	ID3D12Resource *Resource() const { return resource.Get(); }

private:
	std::atomic<ULONG> references{1};
	std::atomic<bool> pinned{false};
	Microsoft::WRL::ComPtr<ID3D12Resource> resource;
	std::vector<float> contents;
	float *mapped = nullptr;
	bool initialized = false;
};

class DX12ResidentParameters
{
public:
	Microsoft::WRL::ComPtr<DX12ResidentParameterPage> Capture(ID3D12Device *device,
		std::span<const float> values)
	{
		std::lock_guard lock(mutex);
		for (const auto &page : pages) {
			if (page && page->Equals(values))
				return page;
		}
		for (auto &page : pages) {
			if (page && !page->CanReuse())
				continue;
			if (!page)
				page = Create(device, values.size());
			if (page)
				page->Write(values);
			return page;
		}
		// Recordings can outlive the cache. Retain an additional immutable page.
		auto page = Create(device, values.size());
		if (page)
			page->Write(values);
		return page;
	}

private:
	static Microsoft::WRL::ComPtr<DX12ResidentParameterPage> Create(ID3D12Device *device, size_t words)
	{
		Microsoft::WRL::ComPtr<DX12ResidentParameterPage> page;
		page.Attach(new (std::nothrow) DX12ResidentParameterPage());
		if (page && !page->Initialize(device, words))
			page.Reset();
		return page;
	}
	std::mutex mutex;
	std::array<Microsoft::WRL::ComPtr<DX12ResidentParameterPage>, 4> pages;
};
