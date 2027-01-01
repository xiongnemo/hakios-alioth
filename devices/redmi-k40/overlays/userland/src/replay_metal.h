/* K40 replay_display=1. The port belongs to CoreAnimation. Borrow exactly
 * its two surfaces for one synchronous transfer. No shadow, staging buffer,
 * CPU pixel path or registration of this device as the compositor's. */
#include "replay_scale.h"

static NSString *const rp_source = @
"#include <metal_stdlib>\n"
"using namespace metal;\n"
"static float3 rp_tex(texture2d<float, access::sample> s, float2 pos, uint4 k) {\n"
"    constexpr sampler bilinear(coord::normalized, address::clamp_to_edge, filter::linear);\n"
"    float2 uv = pos / float2(k.xy);\n"
"    if (k.z == 4) uv = float2(uv.y, 1.0f-uv.x);\n"
"    if (k.z == 3) uv = 1.0f-uv;\n"
"    if (k.z == 7) uv = float2(1.0f-uv.y, uv.x);\n"
"    return s.sample(bilinear, uv, level(0.0f)).rgb;\n"
"}\n"
"kernel void rp_bgra(texture2d<float,access::sample> in0 [[texture(0)]],\n"
"    texture2d<float,access::write> dst [[texture(1)]],\n"
"    constant uint4 &k [[buffer(0)]], uint2 xy [[thread_position_in_grid]]) {\n"
"    if (xy.x >= k.x || xy.y >= k.y) return;\n"
"    dst.write(float4(rp_tex(in0, float2(xy)+0.5f, k), 1.0f), xy);\n"
"}\n"
/* 709 on the non-linear RGB values. Chroma at the centre of each 2x2 block. */
"kernel void rp_nv12(texture2d<float,access::sample> in0 [[texture(0)]],\n"
"    texture2d<float,access::write> y [[texture(1)]], texture2d<float,access::write> uv [[texture(2)]],\n"
"    constant uint4 &k [[buffer(0)]], uint2 xy [[thread_position_in_grid]]) {\n"
"    if (xy.x >= k.x || xy.y >= k.y) return;\n"
"    float3 luma = float3(0.2126f, 0.7152f, 0.0722f);\n"
"    float v = dot(rp_tex(in0, float2(xy)+0.5f, k), luma);\n"
"    y.write(float4(k.w ? (v*219.0f+16.0f)/255.0f : v, 0.0f, 0.0f, 1.0f), xy);\n"
"    if (((xy.x | xy.y) & 1u) == 0u) {\n"
"        float3 c = rp_tex(in0, float2(xy)+1.0f, k);\n"
"        float2 cbcr = (c.br - dot(c, luma)) / float2(1.8556f, 1.5748f);\n"
"        uv.write(float4((cbcr*(k.w ? 224.0f : 255.0f)+128.0f)/255.0f, 0.0f, 1.0f), xy/2u);\n"
"    }\n"
"}\n";

static AliothMetalDevice *rp_device;
static id<MTLCommandQueue> rp_queue;
static id<MTLComputePipelineState> rp_color, rp_video;
static int rp_ready;

/* Compile outside the display thread. Do not keep a surface from the
 * first call. A failed setup is bounded to one attempt in this process. */
static void
rp_prepare(void *unused)
{
	(void)unused;
	int result = RP_NO_DRIVER;
	@autoreleasepool {
		@try {
			io_service_t service = IOServiceGetMatchingService(0, IOServiceMatching("IOAcceleratorES"));
			if (service) {
				rp_device = [[AliothMetalDevice alloc] initWithAcceleratorPort:service];
				IOObjectRelease(service);
			}
			const char *chip = [rp_device mesaDevice] ? mesa.device_name([rp_device mesaDevice]) : NULL;
			if (chip && (strstr(chip, "Adreno") || strstr(chip, "FD650"))) {
				id<MTLDevice> dev = (id)rp_device;
				rp_queue = [dev newCommandQueue];
				NSError *error = nil;
				id<MTLLibrary> lib = [[dev newLibraryWithSource:rp_source options:nil error:&error] autorelease];
				id<MTLFunction> bgra = [[lib newFunctionWithName:@"rp_bgra"] autorelease];
				id<MTLFunction> nv12 = [[lib newFunctionWithName:@"rp_nv12"] autorelease];
				if (bgra) rp_color = [dev newComputePipelineStateWithFunction:bgra error:&error];
				if (nv12) rp_video = [dev newComputePipelineStateWithFunction:nv12 error:&error];
				result = rp_queue && (rp_color || rp_video) ? RP_OK : RP_PIPELINE;
			}
		} @catch (id exception) {
			result = RP_EXCEPTION;
		}
	}
	rw_print("replay: Metal setup status=%d bgra=%d nv12=%d\n", result, rp_color != nil, rp_video != nil);
	__atomic_store_n(&rp_ready, result + 1, __ATOMIC_RELEASE);
}

static id<MTLTexture>
rp_plane(const struct rp_image *s, unsigned plane, MTLPixelFormat format, MTLTextureUsage usage)
{
	MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
	    width:s->w >> plane height:s->h >> plane mipmapped:NO];
	d.usage = usage;
	return [[rp_device aliothTextureFor:d iosurface:s->surface plane:plane allowShadow:NO] autorelease];
}

static int
rp_transfer(const struct rp_pair *p, uint64_t *us)
{
	bool planar = p->out.planes == 2;
	id<MTLComputePipelineState> pipeline = planar ? rp_video : rp_color;
	if (!pipeline) return RP_PIPELINE;
	id<MTLTexture> src = rp_plane(&p->in, 0, MTLPixelFormatBGRA8Unorm, MTLTextureUsageShaderRead);
	id<MTLTexture> dst = rp_plane(&p->out, 0, planar ? MTLPixelFormatR8Unorm : MTLPixelFormatBGRA8Unorm,
	    MTLTextureUsageShaderWrite);
	id<MTLTexture> uv = planar ? rp_plane(&p->out, 1, MTLPixelFormatRG8Unorm, MTLTextureUsageShaderWrite) : nil;
	if (!src || !dst || (planar && !uv)) return RP_IMPORT;

	uint32_t args[] = { (uint32_t)p->out.w, (uint32_t)p->out.h, p->rotation, p->out.format == RP_420V };
	id<MTLCommandBuffer> cb = [rp_queue commandBuffer];
	id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
	if (!enc) return RP_ENCODE;
	[enc setComputePipelineState:pipeline];
	[enc setTexture:src atIndex:0];
	[enc setTexture:dst atIndex:1];
	if (uv) [enc setTexture:uv atIndex:2];
	[enc setBytes:args length:sizeof(args) atIndex:0];
	[enc dispatchThreadgroups:MTLSizeMake((args[0]+7)/8, (args[1]+7)/8, 1)
	    threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
	[enc endEncoding];
	/* Request the driver's completion path with hardware fence times. */
	[cb addCompletedHandler:^(id<MTLCommandBuffer> done) { (void)done; }];
	[cb commit];
	[cb waitUntilCompleted];
	if ([cb status] != MTLCommandBufferStatusCompleted) return RP_FENCE;
	*us = [(AliothMetalCommandBuffer *)(id)cb aliothReplayGPUUs];
	return RP_OK;
}

__attribute__((visibility("default")))
int
alioth_replay_convert(const struct rp_pair *p, uint64_t *us)
{
	if (!p || !us || rp_plan(p, 0, NULL, NULL, 1) != RP_OK) return RP_REQUEST;
	static dispatch_once_t once;
	dispatch_once(&once, ^{
		dispatch_async_f(dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT, 0), NULL, rp_prepare);
	});
	int status = __atomic_load_n(&rp_ready, __ATOMIC_ACQUIRE);
	if (!status) return RP_WARMING;
	if (status != RP_OK + 1) return status - 1;

	@autoreleasepool {
		@try {
			return rp_transfer(p, us);
		} @catch (id exception) {
			return RP_EXCEPTION;
		}
	}
}
