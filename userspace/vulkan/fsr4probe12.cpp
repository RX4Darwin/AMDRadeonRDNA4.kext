//
//  fsr4probe12.cpp
//  AMDRadeonRDNA4
//
//  fsr4probe.cpp's test through D3D12, as games use FSR: vkd3d-proton's d3d12.dll (beside it, WINEDLLOVERRIDES
//  "d3d12,d3d12core=n") on our RADV, with AMD's amd_fidelityfx_loader_dx12.dll and amd_fidelityfx_upscaler_dx12.dll.
//
//  Build (as fsr4probe.cpp; <sdk> = the FSR SDK's Kits/FidelityFX):
//    x86_64-w64-mingw32-g++ -O2 -std=gnu++17 -I <sdk> userspace/vulkan/fsr4probe12.cpp -ld3d12 -static -o fsr4probe12.exe
//
#include "fsr4common.h"
#include <d3d12.h>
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

// A buffer's rows (pitch a multiple of 256) into or out of a texture.
static void copy(ID3D12GraphicsCommandList *cl, ID3D12Resource *buf, ID3D12Resource *tex, DXGI_FORMAT fmt, UINT w, UINT h,
                 UINT pitch, bool toTexture) {
	D3D12_TEXTURE_COPY_LOCATION b = { buf, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT }, t = { tex, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX };
	b.PlacedFootprint = { 0, { fmt, w, h, 1, pitch } };
	t.SubresourceIndex = 0;
	if (toTexture) cl->CopyTextureRegion(&t, 0, 0, 0, &b, 0);
	else cl->CopyTextureRegion(&b, 0, 0, 0, &t, 0);
}

int main(int argc, char **argv) {
	HR(D3D12CreateDevice(0, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&dev)));
	D3D12_FEATURE_DATA_SHADER_MODEL sm = { (D3D_SHADER_MODEL)0x68 };   // 6.8, past what mingw names
	dev->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &sm, sizeof sm);
	printf("D3D12 device made, shader model %x.%x\n", sm.HighestShaderModel >> 4, sm.HighestShaderModel & 15);
	D3D12_COMMAND_QUEUE_DESC qd = { D3D12_COMMAND_LIST_TYPE_DIRECT };
	ID3D12CommandQueue *queue; HR(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)));
	ID3D12CommandAllocator *alloc; HR(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc)));
	ID3D12GraphicsCommandList *cl;
	HR(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, 0, IID_PPV_ARGS(&cl)));
	ID3D12Fence *fence; HR(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)));
	UINT64 fenceValue = 0;
	HANDLE event = CreateEventA(0, FALSE, FALSE, 0);
	auto run = [&]() {   // submit the list, wait for it, open it again
		HR(cl->Close());
		ID3D12CommandList *lists[] = { cl };
		queue->ExecuteCommandLists(1, lists);
		HR(queue->Signal(fence, ++fenceValue));
		HR(fence->SetEventOnCompletion(fenceValue, event));
		WaitForSingleObject(event, INFINITE);
		HR(alloc->Reset()); HR(cl->Reset(alloc, 0));
	};

	ffxCreateBackendDX12Desc backend = { { FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12 }, dev };
	// FSR4PROBE_DLL names another FFX API DLL, such as SDK 1.1's amd_fidelityfx_dx12.dll that FSR 3.1 games ship.
	const char *dll = getenv("FSR4PROBE_DLL");
	Ffx ffx = ffxStart(dll ? dll : "amd_fidelityfx_loader_dx12.dll", dev, &backend.header, argc, argv);

	const D3D12_RESOURCE_STATES srv = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, uavState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
	ID3D12Resource *color = texture(DXGI_FORMAT_R32G32B32A32_FLOAT, RW, RH, false, srv),
	               *depth = texture(DXGI_FORMAT_R32_FLOAT, RW, RH, false, D3D12_RESOURCE_STATE_COPY_DEST),
	               *mv = texture(DXGI_FORMAT_R32G32_FLOAT, RW, RH, false, D3D12_RESOURCE_STATE_COPY_DEST),
	               *exposure = texture(DXGI_FORMAT_R32_FLOAT, 1, 1, false, D3D12_RESOURCE_STATE_COPY_DEST),
	               *out = texture(DXGI_FORMAT_R32G32B32A32_FLOAT, DW, DH, true, uavState);
	float *colorMap, *fixedMap, *readMap; UINT64 *stamps;
	ID3D12Resource *colorBuf = buffer(D3D12_HEAP_TYPE_UPLOAD, (UINT64)RW * RH * 16, (void **)&colorMap),
	               *fixedBuf = buffer(D3D12_HEAP_TYPE_UPLOAD, (UINT64)RW * RH * 12 + 256, (void **)&fixedMap),
	               *readBuf = buffer(D3D12_HEAP_TYPE_READBACK, (UINT64)DW * DH * 16, (void **)&readMap),
	               *stampBuf = buffer(D3D12_HEAP_TYPE_READBACK, 16, (void **)&stamps);
	// depth 0.5 at 0, motion vectors 0 after it, exposure 1 at the end (each at a 512-byte aligned offset)
	for (int i = 0; i < RW * RH; i++) fixedMap[i] = 0.5f;
	memset(fixedMap + RW * RH, 0, (size_t)RW * RH * 8);
	fixedMap[RW * RH * 3] = 1;
	D3D12_TEXTURE_COPY_LOCATION b = { fixedBuf, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT }, t = { 0, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX };
	copy(cl, fixedBuf, depth, DXGI_FORMAT_R32_FLOAT, RW, RH, RW * 4, true);
	t.pResource = mv; b.PlacedFootprint = { (UINT64)RW * RH * 4, { DXGI_FORMAT_R32G32_FLOAT, RW, RH, 1, RW * 8 } };
	cl->CopyTextureRegion(&t, 0, 0, 0, &b, 0);
	t.pResource = exposure; b.PlacedFootprint = { (UINT64)RW * RH * 12, { DXGI_FORMAT_R32_FLOAT, 1, 1, 1, 256 } };
	cl->CopyTextureRegion(&t, 0, 0, 0, &b, 0);
	transition(cl, depth, D3D12_RESOURCE_STATE_COPY_DEST, srv);
	transition(cl, mv, D3D12_RESOURCE_STATE_COPY_DEST, srv);
	transition(cl, exposure, D3D12_RESOURCE_STATE_COPY_DEST, srv);
	run();

	D3D12_QUERY_HEAP_DESC qh = { D3D12_QUERY_HEAP_TYPE_TIMESTAMP, 2 };
	ID3D12QueryHeap *stampHeap; HR(dev->CreateQueryHeap(&qh, IID_PPV_ARGS(&stampHeap)));
	UINT64 freq = 1; HR(queue->GetTimestampFrequency(&freq));

	ffxDispatchDescUpscale dd = dispatchDesc();
	dd.commandList = cl;
	dd.color = ffxApiGetResourceDX12(color, FFX_API_RESOURCE_STATE_COMPUTE_READ);
	dd.depth = ffxApiGetResourceDX12(depth, FFX_API_RESOURCE_STATE_COMPUTE_READ);
	dd.motionVectors = ffxApiGetResourceDX12(mv, FFX_API_RESOURCE_STATE_COMPUTE_READ);
	dd.exposure = ffxApiGetResourceDX12(exposure, FFX_API_RESOURCE_STATE_COMPUTE_READ);
	dd.output = ffxApiGetResourceDX12(out, FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
	double gpuMs[FRAMES];
	for (int f = 0; f < FRAMES; f++) {
		float jx = 0, jy = 0;
		ffxJitter(ffx, f, &jx, &jy);
		renderFrame(colorMap, jx, jy);
		transition(cl, color, srv, D3D12_RESOURCE_STATE_COPY_DEST);
		copy(cl, colorBuf, color, DXGI_FORMAT_R32G32B32A32_FLOAT, RW, RH, RW * 16, true);
		transition(cl, color, D3D12_RESOURCE_STATE_COPY_DEST, srv);
		cl->EndQuery(stampHeap, D3D12_QUERY_TYPE_TIMESTAMP, 0);
		dd.jitterOffset = { jx, jy };
		dd.reset = f == 0;
		FFX(ffx.dispatch(&ffx.ctx, &dd.header));
		cl->EndQuery(stampHeap, D3D12_QUERY_TYPE_TIMESTAMP, 1);
		cl->ResolveQueryData(stampHeap, D3D12_QUERY_TYPE_TIMESTAMP, 0, 2, stampBuf, 0);
		if (f == FRAMES - 1) {
			transition(cl, out, uavState, D3D12_RESOURCE_STATE_COPY_SOURCE);
			copy(cl, readBuf, out, DXGI_FORMAT_R32G32B32A32_FLOAT, DW, DH, DW * 16, false);
			transition(cl, out, D3D12_RESOURCE_STATE_COPY_SOURCE, uavState);
		}
		run();
		gpuMs[f] = (double)(stamps[1] - stamps[0]) * 1000.0 / freq;
	}
	report(readMap, (size_t)DW * 4, colorMap, gpuMs);
	FFX(ffx.destroy(&ffx.ctx, 0));
	return 0;
}
