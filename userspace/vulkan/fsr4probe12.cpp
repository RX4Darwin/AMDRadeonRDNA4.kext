//
//  fsr4probe12.cpp
//  AMDRadeonRDNA4
//
//  fsr4common.h's test through D3D12, as games use FSR: vkd3d-proton's d3d12.dll (beside it, WINEDLLOVERRIDES
//  "d3d12,d3d12core=n") on our RADV, with AMD's amd_fidelityfx_loader_dx12.dll and amd_fidelityfx_upscaler_dx12.dll, or
//  the DLL FSR4PROBE_DLL names (FSR 3.1 games' amd_fidelityfx_dx12.dll, which with the amdxc64 shim and AMD's
//  amdxcffx64.dll gets FSR 4).
//
//  Build (as fsr4probe.cpp; <sdk> = the FSR SDK's Kits/FidelityFX):
//    x86_64-w64-mingw32-g++ -O2 -std=gnu++17 -I <sdk> userspace/vulkan/fsr4probe12.cpp -ld3d12 -static -o fsr4probe12.exe
//
#include "fsr4common.h"
#include <d3d12.h>
#include <tuple>
#include "api/include/dx12/ffx_api_dx12.h"

#define HR(call) do { HRESULT h_ = (call); if (FAILED(h_)) { printf("%s -> 0x%08lx\n", #call, (unsigned long)h_); exit(1); } } while (0)

static ID3D12Device *dev;

static ID3D12Resource *texture(DXGI_FORMAT fmt, UINT w, UINT h, bool uav, D3D12_RESOURCE_STATES state) {
	D3D12_HEAP_PROPERTIES hp = { D3D12_HEAP_TYPE_DEFAULT };
	D3D12_RESOURCE_DESC rd = { D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, w, h, 1, 1, fmt, { 1, 0 }, D3D12_TEXTURE_LAYOUT_UNKNOWN,
	                           uav ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE };
	ID3D12Resource *r;
	HR(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, state, 0, IID_PPV_ARGS(&r)));
	return r;
}

static ID3D12Resource *buffer(D3D12_HEAP_TYPE type, UINT64 bytes, void **map) {
	D3D12_HEAP_PROPERTIES hp = { type };
	D3D12_RESOURCE_DESC rd = { D3D12_RESOURCE_DIMENSION_BUFFER, 0, bytes, 1, 1, 1, DXGI_FORMAT_UNKNOWN, { 1, 0 },
	                           D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE };
	ID3D12Resource *r;
	HR(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, type == D3D12_HEAP_TYPE_UPLOAD ? D3D12_RESOURCE_STATE_GENERIC_READ
	                                : D3D12_RESOURCE_STATE_COPY_DEST, 0, IID_PPV_ARGS(&r)));
	HR(r->Map(0, 0, map));
	return r;
}

static void transition(ID3D12GraphicsCommandList *cl, ID3D12Resource *r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
	D3D12_RESOURCE_BARRIER b = { D3D12_RESOURCE_BARRIER_TYPE_TRANSITION };
	b.Transition = { r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to };
	cl->ResourceBarrier(1, &b);
}

// A buffer's rows from `offset` (a multiple of 512; pitch a multiple of 256) into or out of a texture.
static void copy(ID3D12GraphicsCommandList *cl, ID3D12Resource *buf, UINT64 offset, ID3D12Resource *tex, DXGI_FORMAT fmt, UINT w,
                 UINT h, UINT pitch, bool toTexture) {
	D3D12_TEXTURE_COPY_LOCATION b = { buf, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT }, t = { tex, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX };
	b.PlacedFootprint = { offset, { fmt, w, h, 1, pitch } };
	t.SubresourceIndex = 0;
	if (toTexture) cl->CopyTextureRegion(&t, 0, 0, 0, &b, 0);
	else cl->CopyTextureRegion(&b, 0, 0, 0, &t, 0);
}

static const D3D12_RESOURCE_STATES srv = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, uavState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;

struct D3D12Backend : Backend {
	ffxCreateBackendDX12Desc desc;
	ID3D12CommandQueue *queue;
	ID3D12CommandAllocator *alloc;
	ID3D12GraphicsCommandList *cl;
	ID3D12Fence *fence;
	UINT64 fenceValue = 0;
	HANDLE event;
	ID3D12QueryHeap *stampHeap;
	ID3D12Resource *stampBuf;
	UINT64 *stamps, freq = 1;
	Mode m {};
	ID3D12Resource *color = 0, *depth = 0, *mv = 0, *exposure = 0, *out = 0, *inBuf = 0, *readBuf = 0;
	float *inMap, *readMap;

	void *versionDevice() override { return dev; }
	ffxApiHeader *backendDesc() override { return &desc.header; }

	void run() {   // submit the list, wait for it, open it again
		HR(cl->Close());
		ID3D12CommandList *lists[] = { cl };
		queue->ExecuteCommandLists(1, lists);
		HR(queue->Signal(fence, ++fenceValue));
		HR(fence->SetEventOnCompletion(fenceValue, event));
		WaitForSingleObject(event, INFINITE);
		HR(alloc->Reset()); HR(cl->Reset(alloc, 0));
	}

	void makeImages(const Mode &mode) override {
		for (ID3D12Resource **r : { &color, &depth, &mv, &exposure, &out, &inBuf, &readBuf })
			if (*r) { (*r)->Release(); *r = 0; }
		m = mode;
		color = texture(DXGI_FORMAT_R32G32B32A32_FLOAT, m.rw, m.rh, false, srv);
		depth = texture(DXGI_FORMAT_R32_FLOAT, m.rw, m.rh, false, srv);
		mv = texture(DXGI_FORMAT_R32G32_FLOAT, m.rw, m.rh, false, srv);
		exposure = texture(DXGI_FORMAT_R32_FLOAT, 1, 1, false, D3D12_RESOURCE_STATE_COPY_DEST);
		out = texture(DXGI_FORMAT_R32G32B32A32_FLOAT, m.dw, m.dh, true, uavState);
		// colour, depth, motion vectors, exposure, each at a 512-byte aligned offset (true of these sizes)
		const UINT64 n = (UINT64)m.rw * m.rh;
		inBuf = buffer(D3D12_HEAP_TYPE_UPLOAD, n * 28 + 256, (void **)&inMap);
		readBuf = buffer(D3D12_HEAP_TYPE_READBACK, (UINT64)m.dw * m.dh * 16, (void **)&readMap);
		inMap[n * 7] = 1;   // exposure 1: the scene's values are what the output should hold
		copy(cl, inBuf, n * 28, exposure, DXGI_FORMAT_R32_FLOAT, 1, 1, 256, true);
		transition(cl, exposure, D3D12_RESOURCE_STATE_COPY_DEST, srv);
		run();
	}

	void upload(const float *rgba, const float *d, const float *v) override {
		const size_t n = (size_t)m.rw * m.rh;
		memcpy(inMap, rgba, n * 16); memcpy(inMap + n * 4, d, n * 4); memcpy(inMap + n * 5, v, n * 8);
	}

	double frame(PfnFfxDispatch dispatch, ffxContext *ctx, ffxDispatchDescUpscale dd, bool fresh, bool readback, int repeat) override {
		const UINT64 n = (UINT64)m.rw * m.rh;
		if (fresh) {
			for (auto [tex, fmt, off, bpp] : { std::tuple { color, DXGI_FORMAT_R32G32B32A32_FLOAT, 0ull, 16u },
			                                   std::tuple { depth, DXGI_FORMAT_R32_FLOAT, n * 16, 4u },
			                                   std::tuple { mv, DXGI_FORMAT_R32G32_FLOAT, n * 20, 8u } }) {
				transition(cl, tex, srv, D3D12_RESOURCE_STATE_COPY_DEST);
				copy(cl, inBuf, off, tex, fmt, m.rw, m.rh, m.rw * bpp, true);
				transition(cl, tex, D3D12_RESOURCE_STATE_COPY_DEST, srv);
			}
		}
		dd.commandList = cl;
		dd.color = ffxApiGetResourceDX12(color, FFX_API_RESOURCE_STATE_COMPUTE_READ);
		dd.depth = ffxApiGetResourceDX12(depth, FFX_API_RESOURCE_STATE_COMPUTE_READ);
		dd.motionVectors = ffxApiGetResourceDX12(mv, FFX_API_RESOURCE_STATE_COMPUTE_READ);
		dd.exposure = ffxApiGetResourceDX12(exposure, FFX_API_RESOURCE_STATE_COMPUTE_READ);
		dd.output = ffxApiGetResourceDX12(out, FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
		cl->EndQuery(stampHeap, D3D12_QUERY_TYPE_TIMESTAMP, 0);
		for (int k = 0; k < repeat; k++) FFX(dispatch(ctx, &dd.header));
		cl->EndQuery(stampHeap, D3D12_QUERY_TYPE_TIMESTAMP, 1);
		cl->ResolveQueryData(stampHeap, D3D12_QUERY_TYPE_TIMESTAMP, 0, 2, stampBuf, 0);
		if (readback) {
			transition(cl, out, uavState, D3D12_RESOURCE_STATE_COPY_SOURCE);
			copy(cl, readBuf, 0, out, DXGI_FORMAT_R32G32B32A32_FLOAT, m.dw, m.dh, m.dw * 16, false);
			transition(cl, out, D3D12_RESOURCE_STATE_COPY_SOURCE, uavState);
		}
		run();
		return (double)(stamps[1] - stamps[0]) * 1000.0 / freq / repeat;
	}

	const float *output(size_t *pitch) override { *pitch = (size_t)m.dw * 4; return readMap; }
};

int main(int argc, char **argv) {
	HR(D3D12CreateDevice(0, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&dev)));
	D3D12_FEATURE_DATA_SHADER_MODEL sm = { (D3D_SHADER_MODEL)0x68 };   // 6.8, past what mingw names
	dev->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &sm, sizeof sm);
	printf("D3D12 device made, shader model %x.%x\n", sm.HighestShaderModel >> 4, sm.HighestShaderModel & 15);
	D3D12Backend b;
	b.desc = { { FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12 }, dev };
	D3D12_COMMAND_QUEUE_DESC qd = { D3D12_COMMAND_LIST_TYPE_DIRECT };
	HR(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&b.queue)));
	HR(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&b.alloc)));
	HR(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, b.alloc, 0, IID_PPV_ARGS(&b.cl)));
	HR(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&b.fence)));
	b.event = CreateEventA(0, FALSE, FALSE, 0);
	D3D12_QUERY_HEAP_DESC qh = { D3D12_QUERY_HEAP_TYPE_TIMESTAMP, 2 };
	HR(dev->CreateQueryHeap(&qh, IID_PPV_ARGS(&b.stampHeap)));
	b.stampBuf = buffer(D3D12_HEAP_TYPE_READBACK, 16, (void **)&b.stamps);
	HR(b.queue->GetTimestampFrequency(&b.freq));
	// FSR4PROBE_DLL names another FFX API DLL, such as SDK 1.1's amd_fidelityfx_dx12.dll that FSR 3.1 games ship.
	const char *dll = getenv("FSR4PROBE_DLL");
	return runTest(b, dll ? dll : "amd_fidelityfx_loader_dx12.dll", argc, argv);
}
