#include <dlfcn.h>
#include <sys/mman.h>
// fn_test LIB.metallib: every function of the library through the device's Metal, nil ones and their errors printed.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/message.h>
#import <objc/runtime.h>
#import <dlfcn.h>
#import <mach-o/dyld.h>
int main(int argc, char **argv) {
 @autoreleasepool { setvbuf(stdout, 0, _IONBF, 0);
  if (argc < 2) { printf("usage: fn_test LIB.metallib [name...]\n"); return 2; }
  id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
  printf("device %s (%s)\n", dev.name.UTF8String, NSStringFromClass([(id)dev class]).UTF8String);
  if (argc >= 3 && !strcmp(argv[1], "gotpeek")) {
   void *h = dlopen("/System/Library/PrivateFrameworks/PosterBoard.framework/PosterBoard", RTLD_NOW); (void)h;
   Method mm = class_getInstanceMethod(objc_getClass("PBFPosterExtensionDataStoreMigrator"), sel_registerName("availableDataStoreVersions"));
   Dl_info mi; dladdr((void *)method_getImplementation(mm), &mi);
   long slide = (long)mi.dli_fbase - 0x22332c000L;
   for (int i = 2; i < argc; i++) {
    uintptr_t a = strtoull(argv[i], 0, 16) + slide; void *p = *(void **)a;
    printf("%s -> %p: %s\n", argv[i], p, [[(__bridge id)*(void **)p description] UTF8String]);
   }
   return 0;
  }
  if (argc >= 3 && !strcmp(argv[1], "fprot")) {
   NSURL *u = [NSURL fileURLWithPath:@(argv[2])]; NSError *e = nil; id v = nil;
   for (NSURLResourceKey k in @[NSURLFileProtectionKey, NSURLIsExcludedFromBackupKey, NSURLIsPurgeableKey, NSURLVolumeSupportsFileProtectionKey]) {
    e = nil; v = nil; BOOL ok = [u getResourceValue:&v forKey:k error:&e];
    printf("get %s: %d %s %s\n", k.UTF8String, ok, [[v description] UTF8String], [[e description] UTF8String]);
   }
   e = nil; BOOL ok = [u setResourceValue:NSURLFileProtectionCompleteUntilFirstUserAuthentication forKey:NSURLFileProtectionKey error:&e];
   printf("set protection: %d %s\n", ok, [[e description] UTF8String]);
   e = nil; ok = [u setResourceValue:@YES forKey:NSURLIsExcludedFromBackupKey error:&e];
   printf("set exclude: %d %s\n", ok, [[e description] UTF8String]);
   e = nil; v = nil; [u removeCachedResourceValueForKey:NSURLFileProtectionKey]; [u getResourceValue:&v forKey:NSURLFileProtectionKey error:&e];
   printf("protection now %s\n", [[v description] UTF8String]);
   return 0;
  }
  if (argc >= 5 && !strcmp(argv[1], "pbmigstep")) {
   dlopen("/System/Library/PrivateFrameworks/PosterBoard.framework/PosterBoard", RTLD_NOW);
   Class c = objc_getClass("PBFPosterExtensionDataStoreMigrator"); NSError *err = nil;
   NSURL *u = [NSURL fileURLWithPath:@(argv[2]) isDirectory:YES];
   BOOL ok = ((BOOL (*)(id, SEL, id, unsigned long, unsigned long, BOOL, NSError **))objc_msgSend)((id)c, sel_registerName("migrateDataStoreAtBaseURL:fromVersion:toVersion:cleanupAfterMigrationSucceeds:error:"), u, strtoul(argv[3],0,10), strtoul(argv[4],0,10), NO, &err);
   printf("ok %d error %s\n", ok, [[err description] UTF8String]);
   for (NSError *e = err.userInfo[NSUnderlyingErrorKey]; e; e = e.userInfo[NSUnderlyingErrorKey]) printf("underlying %s\n", e.description.UTF8String);
   return 0;
  }
  if (argc >= 4 && !strcmp(argv[1], "pbsql")) {
   dlopen("/System/Library/PrivateFrameworks/PosterBoard.framework/PosterBoard", RTLD_NOW);
   NSError *err = nil;
   id db = ((id (*)(id, SEL, id, unsigned long, NSError **))objc_msgSend)([objc_getClass("PBFPosterExtensionDataStoreSQLiteDatabase") alloc], sel_registerName("initWithURL:options:error:"), [NSURL fileURLWithPath:@(argv[2])], strtoul(argv[3],0,0), &err);
   printf("db %s\nerror %s\n", [[db description] UTF8String], [[err description] UTF8String]);
   for (NSError *e = err.userInfo[NSUnderlyingErrorKey]; e; e = e.userInfo[NSUnderlyingErrorKey]) printf("underlying %s\n", e.description.UTF8String);
   return 0;
  }
  if (argc >= 3 && !strcmp(argv[1], "pbinspect")) {
   dlopen("/System/Library/PrivateFrameworks/PosterBoard.framework/PosterBoard", RTLD_NOW);
   id m = ((id (*)(id, SEL, id))objc_msgSend)([objc_getClass("PBFPosterExtensionDataStoreMigrator") alloc], sel_registerName("initWithBaseURL:"), [NSURL fileURLWithPath:@(argv[2]) isDirectory:YES]);
   printf("versions %s\n", [[((id (*)(id, SEL))objc_msgSend)(m, sel_registerName("availableDataStoreVersions")) description] UTF8String]);
   printf("upToDate %d\n", ((BOOL (*)(id, SEL))objc_msgSend)(m, sel_registerName("isDataStoreUpToDateForCurrentVersion")));
   printf("mostUpToDateValid %s\n", [[((id (*)(id, SEL))objc_msgSend)(m, sel_registerName("_mostUpToDateValidDataStoreToMigrateFrom")) description] UTF8String]);
   Class c = objc_getClass("PBFPosterExtensionDataStoreMigrator");
   const char *ns[] = {"dataStoreVersion", "minimumDataStoreVersion"};
   for (int ni = 0; ni < 2; ni++) { const char *n = ns[ni];
    SEL s2 = sel_registerName(n); if (class_getClassMethod(c, s2)) printf("+%s %lu\n", n, ((unsigned long (*)(id, SEL))objc_msgSend)((id)c, s2));
    else if ([m respondsToSelector:s2]) printf("-%s %lu\n", n, ((unsigned long (*)(id, SEL))objc_msgSend)(m, s2));
   }
   return 0;
  }
  if (argc >= 3 && !strcmp(argv[1], "pbconform")) {
   dlopen("/System/Library/PrivateFrameworks/PosterBoard.framework/PosterBoard", RTLD_NOW);
   NSURL *u = [NSURL fileURLWithPath:@(argv[2])];
   NSArray *dicts = @[@{NSURLFileProtectionKey: NSURLFileProtectionNone, NSURLIsReadableKey: @YES}];
   for (NSDictionary *d in dicts) { NSError *e = nil;
    BOOL ok = ((BOOL (*)(id, SEL, id, NSError **))objc_msgSend)(u, sel_registerName("pbf_URLIsReachableAndConformToResourceValues:error:"), d, &e);
    id pv = nil; [u getResourceValue:&pv forKey:NSURLFileProtectionKey error:nil]; printf("%s: class %s -> %d %s\n", argv[2], [[pv description] UTF8String], ok, [[e description] UTF8String]); }
   return 0;
  }
  if (argc >= 4 && !strcmp(argv[1], "pbvalid")) {
   dlopen("/System/Library/PrivateFrameworks/PosterBoard.framework/PosterBoard", RTLD_NOW);
   Method mm = class_getInstanceMethod(objc_getClass("PBFPosterExtensionDataStoreMigrator"), sel_registerName("availableDataStoreVersions"));
   Dl_info mi; dladdr((void *)method_getImplementation(mm), &mi);
   BOOL (*f)(id, unsigned long, NSError **) = (BOOL (*)(id, unsigned long, NSError **))((char *)mi.dli_fbase + (0x2233c23bcUL - 0x22332c000UL));
   for (int i = 3; i < argc; i++) { NSError *err = nil;
    BOOL ok = f([NSURL fileURLWithPath:@(argv[2]) isDirectory:YES], strtoul(argv[i], 0, 10), &err);
    printf("version %s valid %d error %s\n", argv[i], ok, [[err description] UTF8String]); }
   return 0;
  }
  if (argc >= 3 && !strcmp(argv[1], "callp")) {
   dlopen("/System/Library/PrivateFrameworks/PosterBoard.framework/PosterBoard", RTLD_NOW);
   Method mm = class_getInstanceMethod(objc_getClass("PBFPosterExtensionDataStoreMigrator"), sel_registerName("availableDataStoreVersions"));
   Dl_info mi; dladdr((void *)method_getImplementation(mm), &mi);
   long slide = (long)mi.dli_fbase - 0x22332c000L;
   id (*f)(void) = (id (*)(void))(strtoull(argv[2], 0, 16) + slide);
   printf("%s\n", [[f() description] UTF8String]);
   return 0;
  }
  if (argc >= 3 && !strcmp(argv[1], "setnone")) {
   for (int i = 2; i < argc; i++) { NSError *e = nil;
    BOOL ok = [[NSURL fileURLWithPath:@(argv[i])] setResourceValue:NSURLFileProtectionNone forKey:NSURLFileProtectionKey error:&e];
    printf("%s: %d %s\n", argv[i], ok, [[e description] UTF8String]); }
   return 0;
  }
  if (argc >= 2 && !strcmp(argv[1], "cadisplay")) {
   dlopen("/System/Library/Frameworks/QuartzCore.framework/QuartzCore", RTLD_NOW);
   Class C = NSClassFromString(@"CADisplay"); id d = [C performSelector:@selector(mainDisplay)];
   printf("CADisplay %s\n", [[d description] UTF8String]);
   for (NSString *k in @[@"refreshRate", @"maximumFramesPerSecond", @"minimumFrameDuration", @"heartbeatRate", @"isPreferredRefreshRateSupported", @"preferredModesRequireRefreshRate", @"currentMode", @"preferredMode", @"availableModes", @"productName", @"name"]) {
    @try { id v = [d valueForKey:k]; printf("  %s = %s\n", k.UTF8String, [[v description] UTF8String]); } @catch (NSException *e) { printf("  %s: n/a\n", k.UTF8String); }
   }
   return 0;
  }
  if (argc >= 2 && !strcmp(argv[1], "ate")) {
   void *h = dlopen("/usr/lib/libate.dylib", RTLD_NOW); if (!h) { printf("dlopen: %s\n", dlerror()); return 1; }
   typedef void *(*create_t)(int, int, int, int, const float *);
   typedef struct { void *texels; struct { uint32_t x, y, z; } size; size_t rowBytes, sliceBytes; } region_t;
   typedef struct { void *blocks; size_t rowBytes, sliceBytes; } blocks_t;
   typedef float (*comp_t)(void *, const region_t *, const blocks_t *, float, uint64_t);
   typedef long (*decomp_t)(void *, const blocks_t *, const region_t *, uint64_t);
   create_t cr = (create_t)dlsym(h, "at_encoder_create"); comp_t co = (comp_t)dlsym(h, "at_encoder_compress_texels"); decomp_t de = (decomp_t)dlsym(h, "at_encoder_decompress_texels");
   const int W = 124; uint8_t *src = malloc(W * W * 4), *dst = malloc(W * W * 4); void *blk = aligned_alloc(16, (W / 4) * (W / 4) * 16);
   for (int y = 0; y < W; y++) for (int x = 0; x < W; x++) { uint8_t *p = src + (y * W + x) * 4; p[0] = x * 2; p[1] = y * 2; p[2] = 128; p[3] = 255; }
   uint64_t flagsets[] = {0, 4, 8, 12};
   for (int fi = 0; fi < 4; fi++) {
    void *enc = cr(5 /* rgba8 */, 1, 1 /* astc 4x4 */, 1, NULL);
    region_t r = { src, { W, W, 1 }, W * 4, W * W * 4 }; blocks_t b = { blk, (W / 4) * 16, (W / 4) * (W / 4) * 16 };
    memset(blk, 0, (W / 4) * (W / 4) * 16);
    float err = co(enc, &r, &b, 0.0f, flagsets[fi]);
    region_t o = { dst, { W, W, 1 }, W * 4, W * W * 4 }; memset(dst, 0, W * W * 4);
    long de_r = de(enc, &b, &o, 0);
    long diff = 0; for (int i = 0; i < W * W * 4; i++) diff += abs((int)src[i] - (int)dst[i]);
    const uint8_t *k = blk;
    printf("flags %llu: err %g, decode %ld, mean |diff| %.2f, block0 %02x%02x%02x%02x%02x%02x%02x%02x, px(60,60) %d %d %d\n", (unsigned long long)flagsets[fi], err, de_r, diff / (double)(W * W * 4), k[0],k[1],k[2],k[3],k[4],k[5],k[6],k[7], dst[(60*W+60)*4], dst[(60*W+60)*4+1], dst[(60*W+60)*4+2]);
   }
   return 0;
  }
  if (argc >= 4 && !strcmp(argv[1], "mmapw")) {
   const char *f = argv[2]; int mode = atoi(argv[3]); const size_t n = 65536;
   unlink(f); int fd = open(f, O_RDWR | O_CREAT, 0644); ftruncate(fd, n);
   uint8_t *m = (uint8_t *)mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
   if (m == MAP_FAILED) { perror("mmap"); return 1; }
   for (size_t i = 0; i < n; i++) m[i] = (uint8_t)(i * 7 + 3);
   if (mode & 1) msync(m, n, MS_SYNC);
   munmap(m, n); if (mode & 2) fsync(fd); close(fd);
   uint8_t *b = (uint8_t *)malloc(n); fd = open(f, O_RDONLY); ssize_t r = read(fd, b, n); close(fd);
   size_t bad = 0, first = n; for (size_t i = 0; i < n; i++) if (b[i] != (uint8_t)(i * 7 + 3)) { bad++; if (first == n) first = i; }
   printf("mmapw mode %d: read %zd, %zu bytes wrong, first at %zu\n", mode, r, bad, first);
   if (argc >= 5) { fd = open(f, O_RDWR); m = (uint8_t *)mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0); for (size_t i = 0; i < n; i++) m[i] = (uint8_t)(i * 5 + 1); close(fd); /* left mapped, no msync */ sleep(atoi(argv[4])); printf("rewrote mapped, slept\n"); }
   return 0;
  }
  if (argc >= 5 && !strcmp(argv[1], "astcstat")) {
   NSData *d = [NSData dataWithContentsOfFile:@(argv[2])]; const int W = atoi(argv[3]); const long stride = atol(argv[4]); const int bpr = W / 4 * 16; const long len = (long)bpr * W / 4;
   id<MTLLibrary> lib = [dev newLibraryWithSource:@"#include <metal_stdlib>\nusing namespace metal;\nkernel void r(texture2d<float> t [[texture(0)]], device uchar4 *o [[buffer(0)]], uint2 g [[thread_position_in_grid]]) { if (g.x < t.get_width() && g.y < t.get_height()) o[g.y * t.get_width() + g.x] = uchar4(clamp(t.read(g), 0.0, 1.0) * 255.0); }" options:nil error:nil];
   id<MTLComputePipelineState> ps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"r"] error:nil];
   id<MTLCommandQueue> q = [dev newCommandQueue];
   for (long off = 0; off + len <= (long)d.length; off += stride) {
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatASTC_4x4_LDR width:W height:W mipmapped:NO];
    id<MTLTexture> t = [dev newTextureWithDescriptor:td];
    [t replaceRegion:MTLRegionMake2D(0,0,W,W) mipmapLevel:0 withBytes:(const uint8_t *)d.bytes + off bytesPerRow:bpr];
    id<MTLBuffer> o = [dev newBufferWithLength:W * W * 4 options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> cb = [q commandBuffer]; id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
    [e setComputePipelineState:ps]; [e setTexture:t atIndex:0]; [e setBuffer:o offset:0 atIndex:0];
    [e dispatchThreadgroups:MTLSizeMake((W + 7) / 8, (W + 7) / 8, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)]; [e endEncoding]; [cb commit]; [cb waitUntilCompleted];
    const uint8_t *p = (const uint8_t *)o.contents; long sum = 0, dark = 0;
    for (int i = 0; i < W * W; i++) { int y = (p[i*4] + p[i*4+1] + p[i*4+2]) / 3; sum += y; if (y < 16) dark++; }
    printf("entry @%ld: mean %ld, dark %ld%%, first block %02x%02x%02x%02x\n", off, sum / (W * W), dark * 100 / (W * W), ((const uint8_t *)d.bytes)[off], ((const uint8_t *)d.bytes)[off+1], ((const uint8_t *)d.bytes)[off+2], ((const uint8_t *)d.bytes)[off+3]);
   }
   return 0;
  }
  if (argc >= 2 && !strcmp(argv[1], "astcfrag")) {
   const int W = 4092, H = 248, T = 124, bpr = T / 4 * 16;
   MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatASTC_4x4_LDR width:W height:H mipmapped:NO];
   td.usage = MTLTextureUsageShaderRead;
   id<MTLTexture> t = [dev newTextureWithDescriptor:td];
   NSMutableData *tile = [NSMutableData dataWithLength:bpr * T / 4];
   for (int x = 0; x < 2; x++) {
    uint8_t *b = (uint8_t *)tile.mutableBytes;
    for (int i = 0; i < (int)tile.length; i += 16) { static const uint8_t ve[8] = {0xfc,0xfd,0xff,0xff,0xff,0xff,0xff,0xff}; memcpy(b + i, ve, 8); uint16_t c[4] = {(uint16_t)(x == 0 ? 0xffff : 0), (uint16_t)(x == 1 ? 0xffff : 0), 0x8000, 0xffff}; memcpy(b + i + 8, c, 8); }
    [t replaceRegion:MTLRegionMake2D(x * T, 0, T, T) mipmapLevel:0 withBytes:tile.bytes bytesPerRow:bpr];
   }
   NSError *err = nil;
   id<MTLLibrary> lib = [dev newLibraryWithSource:@"#include <metal_stdlib>\nusing namespace metal;\nstruct V { float4 p [[position]]; float2 uv; };\nvertex V v(uint i [[vertex_id]]) { float2 q = float2((i << 1) & 2, i & 2); V o; o.p = float4(q * 2.0 - 1.0, 0, 1); o.uv = float2(q.x * (248.0 / 4092.0), (1.0 - q.y) * 0.5); return o; }\nfragment float4 f(V in [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) { return t.sample(s, in.uv); }" options:nil error:&err];
   if (!lib) { printf("library: %s\n", err.description.UTF8String); return 1; }
   MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
   rp.vertexFunction = [lib newFunctionWithName:@"v"]; rp.fragmentFunction = [lib newFunctionWithName:@"f"];
   rp.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
   id<MTLRenderPipelineState> ps = [dev newRenderPipelineStateWithDescriptor:rp error:&err];
   if (!ps) { printf("pipeline: %s\n", err.description.UTF8String); return 1; }
   MTLTextureDescriptor *od = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:64 height:64 mipmapped:NO];
   od.usage = MTLTextureUsageRenderTarget; od.storageMode = MTLStorageModeShared;
   id<MTLTexture> out = [dev newTextureWithDescriptor:od];
   for (int lin = 0; lin < 2; lin++) {
    MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = sd.magFilter = lin ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest; if (lin) sd.mipFilter = MTLSamplerMipFilterLinear;
    id<MTLSamplerState> ss = [dev newSamplerStateWithDescriptor:sd];
    MTLRenderPassDescriptor *pd = [MTLRenderPassDescriptor renderPassDescriptor];
    pd.colorAttachments[0].texture = out; pd.colorAttachments[0].loadAction = MTLLoadActionClear; pd.colorAttachments[0].clearColor = MTLClearColorMake(0.2, 0.2, 0.2, 1); pd.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLCommandBuffer> cb = [[dev newCommandQueue] commandBuffer]; id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:pd];
    [e setRenderPipelineState:ps]; [e setFragmentTexture:t atIndex:0]; [e setFragmentSamplerState:ss atIndex:0];
    [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e endEncoding]; [cb commit]; [cb waitUntilCompleted];
    uint8_t px[64 * 64 * 4]; [out getBytes:px bytesPerRow:256 fromRegion:MTLRegionMake2D(0, 0, 64, 64) mipmapLevel:0];
    int pts[][2] = {{5,5},{20,20},{40,10},{60,30}};
    printf("%s:", lin ? "linear+mip" : "nearest");
    for (int i = 0; i < 4; i++) { uint8_t *c = px + (pts[i][1] * 64 + pts[i][0]) * 4; printf("  (%d,%d) b%d g%d r%d", pts[i][0], pts[i][1], c[0], c[1], c[2]); }
    printf("  status %ld\n", (long)cb.status);
   }
   return 0;
  }
  if (argc >= 2 && !strcmp(argv[1], "astcatlas")) {
   const int W = 4092, H = 248, T = 124, bpr = T / 4 * 16;
   MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatASTC_4x4_LDR width:W height:H mipmapped:NO];
   td.usage = MTLTextureUsageShaderRead;
   id<MTLTexture> t = [dev newTextureWithDescriptor:td];
   NSMutableData *tile = [NSMutableData dataWithLength:bpr * T / 4];
   for (int x = 0; x < 3; x++) {
    uint8_t *b = (uint8_t *)tile.mutableBytes;
    for (int i = 0; i < (int)tile.length; i += 16) { static const uint8_t ve[8] = {0xfc,0xfd,0xff,0xff,0xff,0xff,0xff,0xff}; memcpy(b + i, ve, 8); uint16_t c[4] = {(uint16_t)(x == 0 ? 0xffff : 0), (uint16_t)(x == 1 ? 0xffff : 0), (uint16_t)(x == 2 ? 0xffff : 0), 0xffff}; memcpy(b + i + 8, c, 8); }
    [t replaceRegion:MTLRegionMake2D(x * T, 0, T, T) mipmapLevel:0 withBytes:tile.bytes bytesPerRow:bpr];
   }
   const int bw = W / 4; NSMutableData *all = [NSMutableData dataWithLength:bw * 16 * (H / 4)];
   [t getBytes:all.mutableBytes bytesPerRow:bw * 16 fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
   const uint8_t *a = (const uint8_t *)all.bytes;
   int probes[][2] = {{0,0},{10,10},{31,30},{40,5},{62,0},{70,20},{93,0},{0,31},{40,31}};
   for (int i = 0; i < 9; i++) { const uint8_t *c = a + (probes[i][1] * bw + probes[i][0]) * 16; printf("block (%d,%d): %02x%02x .. r%02x g%02x b%02x\n", probes[i][0], probes[i][1], c[0], c[1], c[9], c[11], c[13]); }
   NSError *err = nil;
   id<MTLLibrary> lib = [dev newLibraryWithSource:@"#include <metal_stdlib>\nusing namespace metal;\nkernel void r(texture2d<float> t [[texture(0)]], device uchar4 *o [[buffer(0)]], uint g [[thread_position_in_grid]]) { const uint2 p[9] = {uint2(0,0),uint2(40,40),uint2(123,123),uint2(130,10),uint2(240,100),uint2(250,10),uint2(370,120),uint2(400,10),uint2(10,200)}; o[g] = uchar4(clamp(t.read(p[g]), 0.0, 1.0) * 255.0); }" options:nil error:&err];
   id<MTLComputePipelineState> ps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"r"] error:&err];
   id<MTLBuffer> o = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
   id<MTLCommandBuffer> cb = [[dev newCommandQueue] commandBuffer]; id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
   [e setComputePipelineState:ps]; [e setTexture:t atIndex:0]; [e setBuffer:o offset:0 atIndex:0];
   [e dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(9, 1, 1)]; [e endEncoding]; [cb commit]; [cb waitUntilCompleted];
   const char *names[9] = {"0,0 R","40,40 R","123,123 R","130,10 G","240,100 G","250,10 B","370,120 B","400,10 -","10,200 -"};
   for (int i = 0; i < 9; i++) { const uint8_t *c = (const uint8_t *)o.contents + i * 4; printf("read %-10s -> %3d %3d %3d %3d\n", names[i], c[0], c[1], c[2], c[3]); }
   return 0;
  }
  if (argc >= 3 && !strcmp(argv[1], "astcsample")) {
   NSData *d = [NSData dataWithContentsOfFile:@(argv[2])]; const int W = 40, H = 40, bpr = W / 4 * 16;
   NSError *err = nil;
   id<MTLLibrary> lib = [dev newLibraryWithSource:@"#include <metal_stdlib>\nusing namespace metal;\nkernel void k(texture2d<float> t [[texture(0)]], device uchar4 *o [[buffer(0)]], uint2 g [[thread_position_in_grid]]) { constexpr sampler s(coord::pixel, filter::nearest); float4 c = t.sample(s, float2(g) + 0.5); o[g.y * 40 + g.x] = uchar4(clamp(c, 0.0, 1.0) * 255.0); }\nkernel void r(texture2d<float> t [[texture(0)]], device uchar4 *o [[buffer(0)]], uint2 g [[thread_position_in_grid]]) { o[g.y * 40 + g.x] = uchar4(clamp(t.read(g), 0.0, 1.0) * 255.0); }" options:nil error:&err];
   if (!lib) { printf("library: %s\n", err.description.UTF8String); return 1; }
   MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:(argc >= 4 ? (MTLPixelFormat)atoi(argv[3]) : MTLPixelFormatASTC_4x4_LDR) width:W height:H mipmapped:NO];
   td.usage = MTLTextureUsageShaderRead;
   id<MTLTexture> t = [dev newTextureWithDescriptor:td];
   [t replaceRegion:MTLRegionMake2D(0,0,W,H) mipmapLevel:0 withBytes:d.bytes bytesPerRow:bpr];
   id<MTLCommandQueue> q = [dev newCommandQueue];
   for (NSString *fn in @[@"k", @"r"]) {
    id<MTLComputePipelineState> ps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:fn] error:&err];
    if (!ps) { printf("pipeline %s: %s\n", fn.UTF8String, err.description.UTF8String); continue; }
    id<MTLBuffer> o = [dev newBufferWithLength:W * H * 4 options:MTLResourceStorageModeShared]; memset(o.contents, 0x11, W * H * 4);
    id<MTLCommandBuffer> cb = [q commandBuffer]; id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
    [e setComputePipelineState:ps]; [e setTexture:t atIndex:0]; [e setBuffer:o offset:0 atIndex:0];
    [e dispatchThreadgroups:MTLSizeMake(5, 5, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)]; [e endEncoding];
    [cb commit]; [cb waitUntilCompleted];
    const uint8_t *p = (const uint8_t *)o.contents;
    printf("%s: status %ld err %s\n", fn.UTF8String, (long)cb.status, cb.error ? cb.error.description.UTF8String : "-");
    int pts[][2] = {{0,0},{3,3},{4,0},{20,20},{39,39},{10,30}};
    for (int i = 0; i < 6; i++) { const uint8_t *c = p + (pts[i][1] * W + pts[i][0]) * 4; printf("  (%d,%d) %3d %3d %3d %3d\n", pts[i][0], pts[i][1], c[0], c[1], c[2], c[3]); }
   }
   return 0;
  }
  if (argc >= 3 && !strcmp(argv[1], "astcbuf")) {
   NSData *d = [NSData dataWithContentsOfFile:@(argv[2])]; const int W = 40, H = 40, bpr = W / 4 * 16, len = bpr * H / 4;
   id<MTLBuffer> b = [dev newBufferWithBytes:d.bytes length:len options:MTLResourceStorageModeShared];
   MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatASTC_4x4_LDR width:W height:H mipmapped:NO];
   td.storageMode = MTLStorageModeShared; td.usage = MTLTextureUsageShaderRead;
   id<MTLTexture> t = [b newTextureWithDescriptor:td offset:0 bytesPerRow:bpr];
   printf("buffer-backed ASTC texture: %s\n", t ? [[(id)t description] UTF8String] : "nil");
   id<MTLTexture> t2 = [dev newTextureWithDescriptor:td];
   [t2 replaceRegion:MTLRegionMake2D(0,0,W,H) mipmapLevel:0 withBytes:d.bytes bytesPerRow:bpr];
   NSMutableData *back = [NSMutableData dataWithLength:len];
   [t2 getBytes:back.mutableBytes bytesPerRow:bpr fromRegion:MTLRegionMake2D(0,0,W,H) mipmapLevel:0];
   printf("plain ASTC texture %s, round trip %s\n", t2 ? "made" : "nil", memcmp(back.bytes, d.bytes, len) ? "DIFFERS" : "same");
   if (t) { NSMutableData *b2 = [NSMutableData dataWithLength:len]; [t getBytes:b2.mutableBytes bytesPerRow:bpr fromRegion:MTLRegionMake2D(0,0,W,H) mipmapLevel:0];
    printf("buffer-backed getBytes %s\n", memcmp(b2.bytes, d.bytes, len) ? "DIFFERS" : "same"); }
   return 0;
  }
  if (argc >= 3 && !strcmp(argv[1], "pbmigrate")) {
   dlopen("/System/Library/PrivateFrameworks/PosterBoard.framework/PosterBoard", RTLD_NOW);
   id m = ((id (*)(id, SEL, id))objc_msgSend)([objc_getClass("PBFPosterExtensionDataStoreMigrator") alloc], sel_registerName("initWithBaseURL:"), [NSURL fileURLWithPath:@(argv[2]) isDirectory:YES]);
   NSError *err = nil;
   id r = ((id (*)(id, SEL, NSError **))objc_msgSend)(m, sel_registerName("migrateDataStoreToCurrentVersion:"), &err);
   printf("result %s\nerror %s\n", [[r description] UTF8String], [[err description] UTF8String]);
   for (NSError *e = err.userInfo[NSUnderlyingErrorKey]; e; e = e.userInfo[NSUnderlyingErrorKey]) printf("underlying %s\n", e.description.UTF8String);
   return 0;
  }
  if (argc >= 4 && !strcmp(argv[1], "whoimpl")) {
   for (int i = 3; i < argc; i++) dlopen(argv[i], RTLD_NOW);
   SEL sel = sel_registerName(argv[2]); unsigned n = 0; Class *cl = objc_copyClassList(&n);
   for (unsigned i = 0; i < n; i++) {
    unsigned mc = 0; Method *ms = class_copyMethodList(cl[i], &mc);
    for (unsigned j = 0; j < mc; j++) if (method_getName(ms[j]) == sel) { Dl_info di = {0}; dladdr((void *)method_getImplementation(ms[j]), &di); printf("-[%s %s] %p %s\n", class_getName(cl[i]), argv[2], (void *)method_getImplementation(ms[j]), di.dli_fname); }
    free(ms); ms = class_copyMethodList(object_getClass((id)cl[i]), &mc);
    for (unsigned j = 0; j < mc; j++) if (method_getName(ms[j]) == sel) { Dl_info di = {0}; dladdr((void *)method_getImplementation(ms[j]), &di); printf("+[%s %s] %p %s\n", class_getName(cl[i]), argv[2], (void *)method_getImplementation(ms[j]), di.dli_fname); }
    free(ms);
   }
   return 0;
  }
  if (argc >= 2 && !strcmp(argv[1], "srdump")) {
   dlopen("/System/Library/PrivateFrameworks/SpotlightResources.framework/SpotlightResources", RTLD_NOW);
   Class C = NSClassFromString(@"SRAssetBundleCache");
   printf("cache file %s\n", [[[C performSelector:@selector(cacheFilePath)] description] UTF8String]);
   id c = [C performSelector:@selector(sharedInstance)];
   @try { id d = [c performSelector:@selector(dumpCache)]; printf("dump %s\n", [[d description] UTF8String]); } @catch (NSException *e) { printf("dump exc %s\n", e.reason.UTF8String); }
   Class R = NSClassFromString(@"SRResources");
   unsigned m = 0; Method *ms = class_copyMethodList(object_getClass((id)R), &m);
   for (unsigned j = 0; j < m; j++) printf("+[SRResources %s]\n", sel_getName(method_getName(ms[j])));
   ms = class_copyMethodList(R, &m);
   for (unsigned j = 0; j < m; j++) printf("-[SRResources %s]\n", sel_getName(method_getName(ms[j])));
   return 0;
  }
  if (argc >= 4 && !strcmp(argv[1], "cfn")) {
   void *h = dlopen(argv[2], RTLD_NOW);
   for (int i = 3; i < argc; i++) {
    void *f = dlsym(h ? h : RTLD_DEFAULT, argv[i]); Dl_info di = {0}; if (f) dladdr(f, &di);
    printf("%s at %p (image base %p)", argv[i], f, di.dli_fbase);
    if (f) printf(" = %ld", (long)((long (*)(void))f)());
    printf("\n");
   }
   return 0;
  }
  if (argc >= 5 && !strcmp(argv[1], "ccall")) {
   void *h = dlopen(argv[2], RTLD_NOW); Class c = objc_getClass(argv[3]); SEL sel = sel_registerName(argv[4]);
   printf("dlopen %p class %s\n", h, c ? "found" : "missing");
   Method m = class_getClassMethod(c, sel); Dl_info mi = {0}; if (m) dladdr((void *)method_getImplementation(m), &mi);
   printf("+[%s %s] imp %p (base %p)\n", argv[3], argv[4], m ? (void *)method_getImplementation(m) : NULL, mi.dli_fbase);
   if (m) printf("= %ld\n", ((long (*)(id, SEL))objc_msgSend)((id)c, sel));
   return 0;
  }
  if (argc >= 3 && !strcmp(argv[1], "methods")) {
   void *h = dlopen(argv[2], RTLD_NOW);
   printf("dlopen %s: %p %s\n", argv[2], h, h ? "" : dlerror());
   Dl_info di; dladdr((void *)objc_msgSend, &di);
   extern intptr_t _dyld_get_image_vmaddr_slide(uint32_t);
   printf("slide %#lx\n", (long)_dyld_get_image_vmaddr_slide(0));
   unsigned n = 0; const char **names = objc_copyClassNamesForImage(argv[2], &n);
   for (unsigned i = 0; i < n; i++) {
    for (int meta = 0; meta < 2; meta++) {
    Class c = meta ? object_getClass((id)objc_getClass(names[i])) : objc_getClass(names[i]); unsigned m = 0; Method *ms = class_copyMethodList(c, &m);
    for (unsigned j = 0; j < m; j++) {
     const char *sn = sel_getName(method_getName(ms[j]));
     for (int k = 3; k < argc; k++) if (strstr(sn, argv[k])) { Dl_info mi; dladdr((void *)method_getImplementation(ms[j]), &mi); printf("%c[%s %s] %p (image %s at %p)\n", meta ? '+' : '-', names[i], sn, (void *)method_getImplementation(ms[j]), mi.dli_fname, mi.dli_fbase); }
    }
    free(ms);
    }
   }
   return 0;
  }
  if (argc >= 2 && !strcmp(argv[1], "mips")) {
   id<MTLCommandQueue> q = [dev newCommandQueue];
   const int W = 256, H = 256; MTLPixelFormat fmt = argc >= 3 ? (MTLPixelFormat)atoi(argv[2]) : MTLPixelFormatBGRA8Unorm;
   uint32_t *px = malloc(W * H * 4); for (int i = 0; i < W * H; i++) px[i] = 0xff3080c0;
   for (int mode = 0; mode < 2; mode++) {
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:W height:H mipmapped:YES];
    d.storageMode = mode ? MTLStorageModePrivate : MTLStorageModeShared; d.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> t = [dev newTextureWithDescriptor:d];
    id<MTLCommandBuffer> cb = [q commandBuffer]; id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
    if (mode) { id<MTLBuffer> src = [dev newBufferWithBytes:px length:W*H*4 options:0];
     [b copyFromBuffer:src sourceOffset:0 sourceBytesPerRow:W*4 sourceBytesPerImage:W*H*4 sourceSize:MTLSizeMake(W,H,1) toTexture:t destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)]; }
    else [t replaceRegion:MTLRegionMake2D(0,0,W,H) mipmapLevel:0 withBytes:px bytesPerRow:W*4];
    [b generateMipmapsForTexture:t];
    id<MTLBuffer> out[9];
    for (int l = 0; l < 9; l++) { int w = W >> l; out[l] = [dev newBufferWithLength:w*w*4 options:0]; memset(out[l].contents, 0x11, w*w*4);
     [b copyFromTexture:t sourceSlice:0 sourceLevel:l sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(w,w,1) toBuffer:out[l] destinationOffset:0 destinationBytesPerRow:w*4 destinationBytesPerImage:w*w*4]; }
    [b endEncoding]; [cb commit]; [cb waitUntilCompleted];
    printf("%s storage, levels %lu, status %ld err %s\n", mode ? "private" : "shared", (unsigned long)t.mipmapLevelCount, (long)cb.status, cb.error ? cb.error.description.UTF8String : "-");
    for (int l = 0; l < 9; l++) { int w = W >> l; uint32_t *o = out[l].contents; printf("  level %d (%dx%d): first %08x mid %08x last %08x\n", l, w, w, o[0], o[(w/2)*w + w/2], o[w*w-1]); }
   }
   return 0;
  }
  if (argc >= 2 && !strcmp(argv[1], "cube")) {
   MTLPixelFormat fmt = argc >= 3 ? (MTLPixelFormat)atoi(argv[2]) : MTLPixelFormatRGBA8Unorm; int bpp = argc >= 4 ? atoi(argv[3]) : 4;
   const int N = 33;
   MTLTextureDescriptor *d = [MTLTextureDescriptor new]; d.textureType = MTLTextureType3D; d.pixelFormat = fmt; d.width = d.height = d.depth = N;
   d.storageMode = MTLStorageModeShared; d.usage = MTLTextureUsageShaderRead;
   id<MTLTexture> t = [dev newTextureWithDescriptor:d];
   printf("3D texture %p type %lu %lux%lux%lu\n", t, (unsigned long)t.textureType, (unsigned long)t.width, (unsigned long)t.height, (unsigned long)t.depth);
   if (!t) return 1;
   uint8_t *in = malloc(N*N*N*bpp), *out = malloc(N*N*N*bpp); for (int i = 0; i < N*N*N*bpp; i++) in[i] = (uint8_t)(i * 7 + 3); memset(out, 0, N*N*N*bpp);
   [t replaceRegion:MTLRegionMake3D(0,0,0,N,N,N) mipmapLevel:0 slice:0 withBytes:in bytesPerRow:N*bpp bytesPerImage:N*N*bpp];
   [t getBytes:out bytesPerRow:N*bpp bytesPerImage:N*N*bpp fromRegion:MTLRegionMake3D(0,0,0,N,N,N) mipmapLevel:0 slice:0];
   int bad = 0, firstbad = -1; for (int i = 0; i < N*N*N*bpp; i++) if (in[i] != out[i]) { if (firstbad < 0) firstbad = i; bad++; }
   printf("replace/getBytes roundtrip: %d bad bytes of %d (first at %d)\n", bad, N*N*N*bpp, firstbad);
   return 0;
  }
  if (argc >= 2 && !strcmp(argv[1], "rtt")) {
   id<MTLCommandQueue> q = [dev newCommandQueue];
   id<MTLBuffer> b = [dev newBufferWithLength:4096 options:0];
   double sum = 0, mx = 0, mn = 1e9; int n = argc >= 3 ? atoi(argv[2]) : 50;
   for (int i = 0; i < n; i++) {
    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder]; [e fillBuffer:b range:NSMakeRange(0, 4096) value:(uint8_t)i]; [e endEncoding];
    __block uint64_t doneAt = 0;
    [cb addCompletedHandler:^(id<MTLCommandBuffer> c) { doneAt = clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }];
    uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    [cb commit]; [cb waitUntilCompleted];
    uint64_t t1 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    double ms = (t1 - t0) / 1e6; sum += ms; if (ms > mx) mx = ms; if (ms < mn) mn = ms;
    if (i < 5) printf("  %d: wait %.3f ms, handler at %.3f ms, gpu %.3f ms\n", i, ms, doneAt ? (doneAt - t0) / 1e6 : -1.0, (cb.GPUEndTime - cb.GPUStartTime) * 1e3);
    usleep(16000);
   }
   printf("rtt over %d: mean %.3f ms min %.3f max %.3f\n", n, sum / n, mn, mx);
   return 0;
  }
  if (argc >= 2 && !strcmp(argv[1], "limits")) {
   for (Class c = [(id)dev class]; c; c = class_getSuperclass(c)) printf("class %s\n", class_getName(c));
   SEL s = sel_registerName("limits");
   if (argc >= 3) {
    int prof = atoi(argv[2]);
    IMP fp = imp_implementationWithBlock(^NSUInteger(id self_) { return (NSUInteger)prof; });
    class_replaceMethod([(id)dev class], sel_registerName("featureProfile"), fp, "Q16@0:8");
    IMP il = class_getMethodImplementation(objc_getClass("_MTLDevice"), sel_registerName("initLimits"));
    printf("calling _MTLDevice initLimits %p with featureProfile %d\n", (void *)il, prof);
    ((void (*)(id, SEL))il)((id)dev, sel_registerName("initLimits"));
   }
   printf("responds %d imp %p\n", (int)[(id)dev respondsToSelector:s], (void *)class_getMethodImplementation([(id)dev class], s));
   if ([(id)dev respondsToSelector:s]) {
    const uint32_t *p = ((const uint32_t *(*)(id, SEL))objc_msgSend)((id)dev, s);
    printf("limits %p\n", p);
    if (p) for (int i = 0; i < 128; i++) printf("%3d: %u%s", i * 4, p[i], i % 4 == 3 ? "\n" : "\t");
   }
   return 0;
  }
  if (argc >= 2 && !strcmp(argv[1], "caps")) {
   const char *sels[] = {"maxTextureWidth2D","maxTextureHeight2D","maxTextureWidth1D","maxTextureDepth3D","maxTextureWidth3D","maxTextureHeight3D",
    "maxTextureDimensionCube","maxTextureLayers","maxTextureBufferWidth","maxBufferLength","maxThreadgroupMemoryLength","maxColorAttachments",
    "maxComputeThreadgroupMemory","maxTotalComputeThreadsPerThreadgroup","maxFragmentInputComponents","maxVertexAttributes",
    "maxTextureDimension2D","maxTexture2DDimension","maximumTextureSize","recommendedMaxWorkingSetSize","maxComputeBuffers","maxFragmentBuffers",
    "maxVertexBuffers","maxFragmentTextures","maxComputeTextures","maxVertexTextures","maxComputeSamplers","maxFramebufferStorageBits",
    "maxRasterizationRateLayerCount","sparseTileSizeInBytes","maxIOCommandsInFlight", 0};
   for (int i = 0; sels[i]; i++) {
    SEL s = sel_registerName(sels[i]);
    if (![(id)dev respondsToSelector:s]) { printf("%-40s (no)\n", sels[i]); continue; }
    unsigned long long v = ((unsigned long long (*)(id, SEL))objc_msgSend)((id)dev, s);
    printf("%-40s %llu\n", sels[i], v);
   }
   return 0;
  }
  NSError *e = nil;
  id<MTLLibrary> lib = [dev newLibraryWithURL:[NSURL fileURLWithPath:@(argv[1])] error:&e];
  printf("library %s: %s %s\n", argv[1], lib ? "ok" : "NIL", e ? e.localizedDescription.UTF8String : "");
  if (!lib) return 1;
  NSArray *names = lib.functionNames;
  if (argc > 2) { NSMutableArray *m = [NSMutableArray array]; for (int i = 2; i < argc; i++) [m addObject:@(argv[i])]; names = m; }
  printf("%lu functions\n", (unsigned long)names.count);
  int nils = 0, kernels = 0;
  for (NSString *n in names) {
   id<MTLFunction> f = [lib newFunctionWithName:n];
   if (!f) { nils++; printf("NIL  %s\n", n.UTF8String); continue; }
   if (f.functionType == MTLFunctionTypeKernel) {
    kernels++;
    NSError *pe = nil;
    id<MTLComputePipelineState> p = [dev newComputePipelineStateWithFunction:f error:&pe];
    printf("%s  kernel %s %s\n", p ? "ok  " : "PIPE", n.UTF8String, pe ? pe.localizedDescription.UTF8String : "");
   } else if (f.functionType != MTLFunctionTypeVertex && f.functionType != MTLFunctionTypeFragment) {
    printf("type %lu %s\n", (unsigned long)f.functionType, n.UTF8String);
   }
  }
  printf("done: %d nil, %d kernels\n", nils, kernels);
 }
 return 0;
}
