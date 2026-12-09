//
//  d3d12probe.c
//  AMDRadeonRDNA4
//
//  D3D12 through vkd3d-proton and Wine on our RADV: the road FSR 4 would take. Makes a D3D12 device, prints the
//  adapter and what the device reports (feature level, shader model, wave and 16-bit operations), then copies a
//  buffer on the GPU (upload heap -> default heap -> readback heap) with a fence, and checks the bytes. With tiled
//  resources tier 2, copies through a reserved buffer and a reserved 2D texture with half their tiles backed.
//  For Windows, with Homebrew's mingw-w64:
//    x86_64-w64-mingw32-gcc -O2 -std=gnu11 userspace/vulkan/d3d12probe.c -o d3d12probe.exe -ld3d12 -ldxgi -ldxguid
//  Run with vkd3d-proton's x64/d3d12.dll and d3d12core.dll beside it: WINEDLLOVERRIDES="d3d12,d3d12core=n" wine d3d12probe.exe
//
//  The Wine that works (rig, 2026-12-08): Gcenx's wine-devel 11.23 for macOS x64 with every Mach-O's code signature REMOVED
//  (codesign --remove-signature). As shipped (16K-page ad-hoc signatures) the x86 kernel refuses it; re-signed ad hoc, our
//  amfi_get_out_of_my_way boot makes it a platform binary, whose task port is immovable, and ntdll's send of it to wineserver
//  is killed (EXC_GUARD ILLEGAL_MOVE). Its win32u loads libvulkan.1.dylib (bundled loader): VK_DRIVER_FILES=<radeon_icd.json>.
//  It has to run in the GUI session (over ssh: a small .app started with open -a), or Wine finds no Vulkan display driver.
//  CrossOver 24 runs coopprobe.exe the same way but its winevulkan has no VK_EXT_shader_float8 and hides maintenance5/6.
//  On the card: feature level 12_1 with tiled resources tier 4 (kext ABI 1.12 + Mesa patches 0015/0016; 11_1 before),
//  shader model 6.8, wave ops, native 16-bit, DXR 1.1; the copy matches, and so does the reserved buffer's.
//
#define COBJMACROS
#define INITGUID
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <stdio.h>

#define OK(call) do { HRESULT h_ = (call); if (FAILED(h_)) { printf("%s -> 0x%08lx\n", #call, (unsigned long)h_); return 1; } } while (0)

static ID3D12Resource *buffer(ID3D12Device *dev, D3D12_HEAP_TYPE heap, UINT64 bytes, D3D12_RESOURCE_STATES state) {
	D3D12_HEAP_PROPERTIES hp = { heap };
	D3D12_RESOURCE_DESC rd = { D3D12_RESOURCE_DIMENSION_BUFFER, 0, bytes, 1, 1, 1, DXGI_FORMAT_UNKNOWN, { 1, 0 },
		D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE };
	ID3D12Resource *r = NULL;
	HRESULT h = ID3D12Device_CreateCommittedResource(dev, &hp, D3D12_HEAP_FLAG_NONE, &rd, state, NULL, &IID_ID3D12Resource, (void **)&r);
	if (FAILED(h)) printf("CreateCommittedResource(heap %d) -> 0x%08lx\n", heap, (unsigned long)h);
	return r;
}

int main(void) {
	IDXGIFactory4 *factory; IDXGIAdapter1 *adapter;
	OK(CreateDXGIFactory1(&IID_IDXGIFactory4, (void **)&factory));
	OK(IDXGIFactory4_EnumAdapters1(factory, 0, &adapter));
	DXGI_ADAPTER_DESC1 ad; IDXGIAdapter1_GetDesc1(adapter, &ad);
	printf("adapter: %ls, vendor 0x%04x device 0x%04x, %llu MiB dedicated\n", ad.Description, ad.VendorId, ad.DeviceId,
	       (unsigned long long)(ad.DedicatedVideoMemory >> 20));
	ID3D12Device *dev;
	OK(D3D12CreateDevice((IUnknown *)adapter, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device, (void **)&dev));   /* 11_0: to see what 12_0 lacks */

	static const D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_12_0, D3D_FEATURE_LEVEL_12_1, D3D_FEATURE_LEVEL_12_2 };
	D3D12_FEATURE_DATA_FEATURE_LEVELS fl = { 5, levels };
	ID3D12Device_CheckFeatureSupport(dev, D3D12_FEATURE_FEATURE_LEVELS, &fl, sizeof fl);
	D3D12_FEATURE_DATA_SHADER_MODEL sm = { (D3D_SHADER_MODEL)0x68 };   /* 6.8 (mingw-w64 14 names up to 6.7) */
	while (FAILED(ID3D12Device_CheckFeatureSupport(dev, D3D12_FEATURE_SHADER_MODEL, &sm, sizeof sm)) && sm.HighestShaderModel > D3D_SHADER_MODEL_5_1)
		sm.HighestShaderModel--;
	D3D12_FEATURE_DATA_D3D12_OPTIONS o = {0};
	ID3D12Device_CheckFeatureSupport(dev, D3D12_FEATURE_D3D12_OPTIONS, &o, sizeof o);
	/* what feature level 12_0 needs besides 11_1 (vkd3d-proton's d3d12_device_caps_init_feature_level), and 12_1 */
	printf("tiled resources tier %d, resource binding tier %d, typed UAV loads %d, logic op %d, ROVs %d, conservative raster tier %d\n",
	       o.TiledResourcesTier, o.ResourceBindingTier, o.TypedUAVLoadAdditionalFormats, o.OutputMergerLogicOp, o.ROVsSupported,
	       o.ConservativeRasterizationTier);
	D3D12_FEATURE_DATA_D3D12_OPTIONS1 o1 = {0};
	ID3D12Device_CheckFeatureSupport(dev, D3D12_FEATURE_D3D12_OPTIONS1, &o1, sizeof o1);
	D3D12_FEATURE_DATA_D3D12_OPTIONS4 o4 = {0};
	ID3D12Device_CheckFeatureSupport(dev, D3D12_FEATURE_D3D12_OPTIONS4, &o4, sizeof o4);
	D3D12_FEATURE_DATA_D3D12_OPTIONS5 o5 = {0};
	ID3D12Device_CheckFeatureSupport(dev, D3D12_FEATURE_D3D12_OPTIONS5, &o5, sizeof o5);
	printf("feature level 0x%x, shader model %d.%d, wave ops %d (lanes %u-%u), native 16-bit %d, raytracing tier %d\n",
	       fl.MaxSupportedFeatureLevel, sm.HighestShaderModel >> 4, sm.HighestShaderModel & 15, o1.WaveOps,
	       o1.WaveLaneCountMin, o1.WaveLaneCountMax, o4.Native16BitShaderOpsSupported, o5.RaytracingTier);

	enum { kBytes = 1 << 20 };
	ID3D12Resource *up = buffer(dev, D3D12_HEAP_TYPE_UPLOAD, kBytes, D3D12_RESOURCE_STATE_GENERIC_READ);
	ID3D12Resource *vram = buffer(dev, D3D12_HEAP_TYPE_DEFAULT, kBytes, D3D12_RESOURCE_STATE_COPY_DEST);
	ID3D12Resource *back = buffer(dev, D3D12_HEAP_TYPE_READBACK, kBytes, D3D12_RESOURCE_STATE_COPY_DEST);
	if (!up || !vram || !back) return 1;
	UINT32 *p; D3D12_RANGE none = { 0, 0 };
	OK(ID3D12Resource_Map(up, 0, &none, (void **)&p));
	for (UINT32 i = 0; i < kBytes / 4; i++) p[i] = i * 2654435761u;
	ID3D12Resource_Unmap(up, 0, NULL);

	D3D12_COMMAND_QUEUE_DESC qd = { D3D12_COMMAND_LIST_TYPE_DIRECT };
	ID3D12CommandQueue *q; ID3D12CommandAllocator *alloc; ID3D12GraphicsCommandList *cl; ID3D12Fence *fence;
	OK(ID3D12Device_CreateCommandQueue(dev, &qd, &IID_ID3D12CommandQueue, (void **)&q));
	OK(ID3D12Device_CreateCommandAllocator(dev, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, (void **)&alloc));
	OK(ID3D12Device_CreateCommandList(dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, NULL, &IID_ID3D12GraphicsCommandList, (void **)&cl));
	ID3D12GraphicsCommandList_CopyBufferRegion(cl, vram, 0, up, 0, kBytes);
	D3D12_RESOURCE_BARRIER b = { D3D12_RESOURCE_BARRIER_TYPE_TRANSITION };
	b.Transition.pResource = vram;
	b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
	b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
	b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
	ID3D12GraphicsCommandList_ResourceBarrier(cl, 1, &b);
	ID3D12GraphicsCommandList_CopyBufferRegion(cl, back, 0, vram, 0, kBytes);
	OK(ID3D12GraphicsCommandList_Close(cl));
	OK(ID3D12Device_CreateFence(dev, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void **)&fence));
	ID3D12CommandQueue_ExecuteCommandLists(q, 1, (ID3D12CommandList **)&cl);
	OK(ID3D12CommandQueue_Signal(q, fence, 1));
	HANDLE ev = CreateEventA(NULL, FALSE, FALSE, NULL);
	OK(ID3D12Fence_SetEventOnCompletion(fence, 1, ev));
	if (WaitForSingleObject(ev, 5000) != WAIT_OBJECT_0) { printf("copy: fence not reached in 5 s\n"); return 1; }
	D3D12_RANGE all = { 0, kBytes };
	OK(ID3D12Resource_Map(back, 0, &all, (void **)&p));
	UINT32 bad = 0;
	for (UINT32 i = 0; i < kBytes / 4; i++) bad += p[i] != i * 2654435761u;
	printf("copy of 1 MiB through VRAM: %s (%u dwords wrong)\n", bad ? "WRONG" : "ok", bad);
	ID3D12Resource_Unmap(back, 0, NULL);
	if (bad || o.TiledResourcesTier < D3D12_TILED_RESOURCES_TIER_2)
		return bad ? 2 : 0;

	/* A reserved buffer of four 64 KiB tiles, tiles 1 and 3 backed by a heap. Copied into from the upload buffer and
	 * back out: the backed tiles hold the data, the others drop the writes and read zero (tier 2). */
	enum { kTile = 65536 };
	D3D12_HEAP_DESC hd = { 2 * kTile, { D3D12_HEAP_TYPE_DEFAULT }, D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT, D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS };
	ID3D12Heap *heap;
	OK(ID3D12Device_CreateHeap(dev, &hd, &IID_ID3D12Heap, (void **)&heap));
	D3D12_RESOURCE_DESC rd = { D3D12_RESOURCE_DIMENSION_BUFFER, 0, 4 * kTile, 1, 1, 1, DXGI_FORMAT_UNKNOWN, { 1, 0 },
		D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE };
	ID3D12Resource *tiled;
	OK(ID3D12Device_CreateReservedResource(dev, &rd, D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource, (void **)&tiled));
	D3D12_TILED_RESOURCE_COORDINATE at[2] = { { 1 }, { 3 } };
	D3D12_TILE_REGION_SIZE one[2] = { { 1 }, { 1 } };
	D3D12_TILE_RANGE_FLAGS flags[2] = { D3D12_TILE_RANGE_FLAG_NONE, D3D12_TILE_RANGE_FLAG_NONE };
	UINT heapTile[2] = { 0, 1 }, count[2] = { 1, 1 };
	ID3D12CommandQueue_UpdateTileMappings(q, tiled, 2, at, one, heap, 2, flags, heapTile, count, D3D12_TILE_MAPPING_FLAG_NONE);
	OK(ID3D12CommandAllocator_Reset(alloc));
	OK(ID3D12GraphicsCommandList_Reset(cl, alloc, NULL));
	ID3D12GraphicsCommandList_CopyBufferRegion(cl, tiled, 0, up, 0, 4 * kTile);
	b.Transition.pResource = tiled;
	ID3D12GraphicsCommandList_ResourceBarrier(cl, 1, &b);
	ID3D12GraphicsCommandList_CopyBufferRegion(cl, back, 0, tiled, 0, 4 * kTile);
	OK(ID3D12GraphicsCommandList_Close(cl));
	ID3D12CommandQueue_ExecuteCommandLists(q, 1, (ID3D12CommandList **)&cl);
	OK(ID3D12CommandQueue_Signal(q, fence, 2));
	OK(ID3D12Fence_SetEventOnCompletion(fence, 2, ev));
	if (WaitForSingleObject(ev, 5000) != WAIT_OBJECT_0) { printf("tiled: fence not reached in 5 s\n"); return 1; }
	OK(ID3D12Resource_Map(back, 0, &all, (void **)&p));
	UINT32 wrong[4] = { 0 };
	for (UINT32 i = 0; i < 4 * kTile / 4; i++) {
		const UINT32 tile = i / (kTile / 4), want = (tile & 1) ? i * 2654435761u : 0;
		wrong[tile] += p[i] != want;
	}
	bad = wrong[0] + wrong[1] + wrong[2] + wrong[3];
	printf("reserved buffer, tiles 1 and 3 backed: %s (dwords wrong per tile: %u %u %u %u)\n", bad ? "WRONG" : "ok",
	       wrong[0], wrong[1], wrong[2], wrong[3]);
	ID3D12Resource_Unmap(back, 0, NULL);
	if (bad)
		return 3;

	/* A reserved 512x512 RGBA8 texture: 4x4 tiles of 128x128 texels, the even squares of a checkerboard backed. The upload
	 * buffer's 1 MiB is copied in as its texels and back out: backed tiles hold them, the others read zero. */
	enum { kSide = 512, kTileSide = 128, kTiles = (kSide / kTileSide) * (kSide / kTileSide) };
	D3D12_HEAP_DESC th = { kTiles / 2 * kTile, { D3D12_HEAP_TYPE_DEFAULT }, D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT,
		D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES };
	ID3D12Heap *theap;
	OK(ID3D12Device_CreateHeap(dev, &th, &IID_ID3D12Heap, (void **)&theap));
	D3D12_RESOURCE_DESC td = { D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, kSide, kSide, 1, 1, DXGI_FORMAT_R8G8B8A8_UINT, { 1, 0 },
		D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE, D3D12_RESOURCE_FLAG_NONE };
	ID3D12Resource *tex;
	OK(ID3D12Device_CreateReservedResource(dev, &td, D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource, (void **)&tex));
	D3D12_TILED_RESOURCE_COORDINATE squares[kTiles / 2];
	D3D12_TILE_REGION_SIZE single[kTiles / 2];
	D3D12_TILE_RANGE_FLAGS none8[kTiles / 2];
	UINT starts[kTiles / 2], ones[kTiles / 2], n = 0;
	for (UINT ty = 0; ty < kSide / kTileSide; ty++)
		for (UINT tx = 0; tx < kSide / kTileSide; tx++)
			if (!((tx + ty) & 1)) {
				squares[n] = (D3D12_TILED_RESOURCE_COORDINATE) { tx, ty, 0, 0 };
				single[n] = (D3D12_TILE_REGION_SIZE) { 1 };
				none8[n] = D3D12_TILE_RANGE_FLAG_NONE;
				starts[n] = n;
				ones[n] = 1;
				n++;
			}
	ID3D12CommandQueue_UpdateTileMappings(q, tex, n, squares, single, theap, n, none8, starts, ones, D3D12_TILE_MAPPING_FLAG_NONE);
	D3D12_TEXTURE_COPY_LOCATION texAt = { tex, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX }, upAt = { up, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT },
		backAt = { back, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT };
	upAt.PlacedFootprint.Footprint = (D3D12_SUBRESOURCE_FOOTPRINT) { DXGI_FORMAT_R8G8B8A8_UINT, kSide, kSide, 1, kSide * 4 };
	backAt.PlacedFootprint = upAt.PlacedFootprint;
	OK(ID3D12CommandAllocator_Reset(alloc));
	OK(ID3D12GraphicsCommandList_Reset(cl, alloc, NULL));
	ID3D12GraphicsCommandList_CopyTextureRegion(cl, &texAt, 0, 0, 0, &upAt, NULL);
	b.Transition.pResource = tex;
	ID3D12GraphicsCommandList_ResourceBarrier(cl, 1, &b);
	ID3D12GraphicsCommandList_CopyTextureRegion(cl, &backAt, 0, 0, 0, &texAt, NULL);
	OK(ID3D12GraphicsCommandList_Close(cl));
	ID3D12CommandQueue_ExecuteCommandLists(q, 1, (ID3D12CommandList **)&cl);
	OK(ID3D12CommandQueue_Signal(q, fence, 3));
	OK(ID3D12Fence_SetEventOnCompletion(fence, 3, ev));
	if (WaitForSingleObject(ev, 5000) != WAIT_OBJECT_0) { printf("tiled texture: fence not reached in 5 s\n"); return 1; }
	if (ID3D12Device_GetDeviceRemovedReason(dev) != S_OK) { printf("tiled texture: device removed\n"); return 1; }
	OK(ID3D12Resource_Map(back, 0, &all, (void **)&p));
	UINT32 wrongBacked = 0, wrongEmpty = 0;
	for (UINT32 i = 0; i < kSide * kSide; i++) {
		const UINT32 x = i % kSide, y = i / kSide, backed = !(((x / kTileSide) + (y / kTileSide)) & 1);
		if (backed) wrongBacked += p[i] != i * 2654435761u;
		else wrongEmpty += p[i] != 0;
	}
	printf("reserved 512x512 texture, checkerboard of 8 of 16 tiles backed: %s (texels wrong: %u in backed tiles, %u in empty)\n",
	       wrongBacked + wrongEmpty ? "WRONG" : "ok", wrongBacked, wrongEmpty);
	return wrongBacked + wrongEmpty ? 4 : 0;
}
