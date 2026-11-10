#include <stdexcept>

#include "rhi/dx12_0/dx_swapchain.h"
#include "rhi/dx12_0/dx_device.h"

namespace mv::backend::dx12_0
{
	void DxSwapchain::initialize(DxDevice* device, void* hwnd)
	{
		RECT rect;
		GetClientRect((HWND)hwnd, &rect);

		DXGI_SWAP_CHAIN_DESC1 desc{};
		desc.Width = (UINT)(rect.right - rect.left);
		desc.Height = (UINT)(rect.bottom - rect.top);
		desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		desc.BufferCount = 2;
		desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
		desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
		desc.SampleDesc.Count = 1;

		// Latency-waitable: without it DXGI lets three presents pile up ahead of
		// the display, and that queue -- on top of the frames in flight -- is
		// what a heavy mouse is made of. acquireNextImage blocks on the waitable
		// until the queue has room.
		desc.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;

		wrl::ComPtr<IDXGISwapChain1> swapchain;
		device->factory()->CreateSwapChainForHwnd(device->graphicsQueue(), (HWND)hwnd, &desc, nullptr, nullptr, swapchain.GetAddressOf());
		swapchain.As(&swapchain_);

		// Two, not one: one queued present serialises the CPU against the display
		// and costs the CPU/GPU overlap in BOTH configs (Debug ~55 -> ~39 fps,
		// Release ~80 -> ~54); two keeps the pipeline while still halving the
		// default queue's lag.
		swapchain_->SetMaximumFrameLatency(2);
		frameLatencyWaitable_ = swapchain_->GetFrameLatencyWaitableObject();

		imageCount_ = desc.BufferCount;
		format_ = desc.Format;
		width_ = desc.Width;
		height_ = desc.Height;
		imageIndex_ = swapchain_->GetCurrentBackBufferIndex();

		device_ = device;
	}

	void DxSwapchain::deinitialize()
	{
		if (frameLatencyWaitable_)
		{
			CloseHandle(frameLatencyWaitable_);
			frameLatencyWaitable_ = nullptr;
		}

		swapchain_.Reset();
	}

	void DxSwapchain::resize(u32 width, u32 height)
	{
		// Zero for the counts and the format means "keep what you have"; the flags do
		// NOT enjoy that convention -- ResizeBuffers replaces them wholesale, so the
		// latency-waitable flag has to be restated or the waitable handle goes stale.
		if (FAILED(swapchain_->ResizeBuffers(0, width, height, DXGI_FORMAT_UNKNOWN,
			DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT)))
		{
			throw std::exception("Failed to resize swap chain buffers");
		}

		width_ = width;
		height_ = height;

		// The index is not preserved across a resize.
		imageIndex_ = swapchain_->GetCurrentBackBufferIndex();
	}

	void DxSwapchain::present(ID3D12CommandQueue* queue)
	{
		swapchain_->Present(0, 0);
	}
}
