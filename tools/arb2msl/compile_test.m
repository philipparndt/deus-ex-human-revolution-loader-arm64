// Translates dumped ARB programs (DXH_GLPROG_STATS=<dir>) to MSL and compiles
// them with Metal: success rate, compile time, pipeline build time.
//
//   make arb2msl-test && build/tools/arb2msl-test <dir> [-j] [-dump <outdir>] [-archive <file>]
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <mach/mach_time.h>

#include "../../src/host/mtl/arb2msl.h"

static double now_ms(void) {
    static mach_timebase_info_data_t tb;
    if (!tb.denom) mach_timebase_info(&tb);
    return (double)mach_absolute_time() * tb.numer / tb.denom / 1e6;
}

static NSString *const generic_src =
    @"#include <metal_stdlib>\nusing namespace metal;\n"
     "struct VOut { float4 pos [[position]];\n"
     "  float4 t0 [[user(t0)]]; float4 t1 [[user(t1)]]; float4 t2 [[user(t2)]]; float4 t3 [[user(t3)]];\n"
     "  float4 t4 [[user(t4)]]; float4 t5 [[user(t5)]]; float4 t6 [[user(t6)]]; float4 t7 [[user(t7)]];\n"
     "  float4 c0 [[user(c0)]]; float4 c1 [[user(c1)]]; };\n"
     "vertex VOut gen_vp(uint vid [[vertex_id]]) { VOut o = {}; o.pos = float4(float(vid & 1), float(vid >> 1), 0, 1); return o; }\n"
     "fragment float4 gen_fp(VOut in [[stage_in]]) { return in.t0; }\n";

// Fragment function with the alpha test off (function constant 0 = 7, GL_ALWAYS).
static id<MTLFunction> fragment_function(id<MTLLibrary> lib) {
    MTLFunctionConstantValues *cv = [MTLFunctionConstantValues new];
    int v = 7;
    [cv setConstantValue:&v type:MTLDataTypeInt atIndex:0];
    return [lib newFunctionWithName:@"dx_fp" constantValues:cv error:nil];
}

struct result { int ok_translate, ok_compile, ok_pipeline; double t_compile, t_pipeline; char err[512]; };

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc < 2) { fprintf(stderr, "usage: %s <dir> [-j] [-dump outdir] [-archive file]\n", argv[0]); return 2; }
        const char *dir = argv[1], *dump = NULL, *archive_path = NULL;
        bool parallel = false;
        bool fast = false, size_opt = false, libonly = false;
        uint32_t salt = 0; // nonzero: unique source text, defeats Metal's shader cache
        for (int i = 2; i < argc; i++) {
            if (!strcmp(argv[i], "-j")) parallel = true;
            else if (!strcmp(argv[i], "-dump") && i + 1 < argc) dump = argv[++i];
            else if (!strcmp(argv[i], "-archive") && i + 1 < argc) archive_path = argv[++i];
            else if (!strcmp(argv[i], "-salt")) salt = arc4random();
            else if (!strcmp(argv[i], "-fast")) fast = true;
            else if (!strcmp(argv[i], "-size")) size_opt = true;
            else if (!strcmp(argv[i], "-libonly")) libonly = true;
        }
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        printf("device: %s\n", dev.name.UTF8String);
        NSError *err = nil;
        id<MTLLibrary> generic = [dev newLibraryWithSource:generic_src options:nil error:&err];
        if (!generic) { fprintf(stderr, "generic: %s\n", err.localizedDescription.UTF8String); return 1; }
        id<MTLFunction> gvp = [generic newFunctionWithName:@"gen_vp"], gfp = [generic newFunctionWithName:@"gen_fp"];

        id<MTLBinaryArchive> archive = nil;
        bool archive_existed = false;
        if (archive_path) {
            MTLBinaryArchiveDescriptor *ad = [MTLBinaryArchiveDescriptor new];
            if ([[NSFileManager defaultManager] fileExistsAtPath:@(archive_path)]) {
                ad.url = [NSURL fileURLWithPath:@(archive_path)];
                archive_existed = true;
            }
            archive = [dev newBinaryArchiveWithDescriptor:ad error:&err];
            if (!archive) { fprintf(stderr, "archive: %s\n", err.localizedDescription.UTF8String); return 1; }
            printf("binary archive: %s (%s)\n", archive_path, archive_existed ? "loaded" : "new");
        }

        NSArray<NSString *> *files = [[[NSFileManager defaultManager] contentsOfDirectoryAtPath:@(dir) error:nil]
            filteredArrayUsingPredicate:[NSPredicate predicateWithFormat:@"SELF ENDSWITH '.txt'"]];
        files = [files sortedArrayUsingSelector:@selector(compare:)];
        int n = (int)files.count;
        struct result *res = calloc(n, sizeof *res);
        MTLCompileOptions *opts = [MTLCompileOptions new];
        opts.languageVersion = MTLLanguageVersion2_4;
        opts.mathMode = fast ? MTLMathModeFast : MTLMathModeSafe;
        if (size_opt) opts.optimizationLevel = MTLLibraryOptimizationLevelSize;

        double t0 = now_ms();
        void (^one)(size_t) = ^(size_t i) {
            @autoreleasepool {
                struct result *r = &res[i];
                NSString *path = [@(dir) stringByAppendingPathComponent:files[i]];
                NSData *d = [NSData dataWithContentsOfFile:path];
                struct arb_info info;
                char e[512];
                char *msl = arb2msl(d.bytes, (int)d.length, &info, e, sizeof e);
                if (!msl) { snprintf(r->err, sizeof r->err, "translate: %s", e); return; }
                r->ok_translate = 1;
                if (dump) {
                    NSString *o = [[@(dump) stringByAppendingPathComponent:[files[i] stringByDeletingPathExtension]]
                        stringByAppendingPathExtension:@"metal"];
                    [[NSData dataWithBytes:msl length:strlen(msl)] writeToFile:o atomically:NO];
                }
                NSError *ce = nil;
                double a = now_ms();
                NSString *text = salt ? [NSString stringWithFormat:@"// %u\n%s", salt, msl] : @(msl);
                id<MTLLibrary> lib = [dev newLibraryWithSource:text options:opts error:&ce];
                r->t_compile = now_ms() - a;
                free(msl);
                if (!lib) { snprintf(r->err, sizeof r->err, "compile: %s", ce.localizedDescription.UTF8String); return; }
                r->ok_compile = 1;
                if (libonly) { r->ok_pipeline = 1; return; }
                MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
                pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
                pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
                if (info.vertex) {
                    pd.vertexFunction = [lib newFunctionWithName:@"dx_vp"];
                    pd.fragmentFunction = gfp;
                    MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
                    for (int k = 0; k < 16; k++) {
                        if (!(info.attribs >> k & 1) && !(k == 15 && !info.attribs)) continue;
                        vd.attributes[k].format = MTLVertexFormatFloat4;
                        vd.attributes[k].offset = 16 * k;
                        vd.attributes[k].bufferIndex = 0;
                    }
                    vd.layouts[0].stride = 256;
                    pd.vertexDescriptor = vd;
                } else {
                    pd.vertexFunction = gvp;
                    pd.fragmentFunction = fragment_function(lib);
                }
                if (archive) pd.binaryArchives = @[ archive ];
                a = now_ms();
                id<MTLRenderPipelineState> ps = [dev newRenderPipelineStateWithDescriptor:pd error:&ce];
                r->t_pipeline = now_ms() - a;
                if (!ps) { snprintf(r->err, sizeof r->err, "pipeline: %s", ce.localizedDescription.UTF8String); return; }
                r->ok_pipeline = 1;
                if (archive && !archive_existed) {
                    @synchronized(archive) {
                        if (![archive addRenderPipelineFunctionsWithDescriptor:pd error:&ce])
                            snprintf(r->err, sizeof r->err, "archive add: %s", ce.localizedDescription.UTF8String);
                    }
                }
            }
        };
        if (parallel) dispatch_apply(n, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), one);
        else for (int i = 0; i < n; i++) one(i);
        double total = now_ms() - t0;

        int tr = 0, co = 0, pi = 0;
        double tc = 0, tp = 0, mc = 0, mp = 0;
        NSMutableDictionary<NSString *, NSNumber *> *reasons = [NSMutableDictionary new];
        NSMutableDictionary<NSString *, NSString *> *example = [NSMutableDictionary new];
        for (int i = 0; i < n; i++) {
            tr += res[i].ok_translate, co += res[i].ok_compile, pi += res[i].ok_pipeline;
            tc += res[i].t_compile, tp += res[i].t_pipeline;
            if (res[i].t_compile > mc) mc = res[i].t_compile;
            if (res[i].t_pipeline > mp) mp = res[i].t_pipeline;
            if (res[i].err[0]) {
                NSString *k = [@(res[i].err) substringToIndex:MIN(140, strlen(res[i].err))];
                reasons[k] = @(reasons[k].intValue + 1);
                if (!example[k]) example[k] = files[i];
            }
        }
        printf("%d programs: %d translated, %d compiled, %d pipelines\n", n, tr, co, pi);
        printf("compile  avg %.2f ms, max %.1f ms, sum %.0f ms\n", co ? tc / co : 0, mc, tc);
        printf("pipeline avg %.2f ms, max %.1f ms, sum %.0f ms\n", pi ? tp / pi : 0, mp, tp);
        printf("wall %.0f ms%s\n", total, parallel ? " (parallel)" : "");
        NSArray *keys = [reasons keysSortedByValueUsingComparator:^(NSNumber *a, NSNumber *b) { return [b compare:a]; }];
        for (NSString *k in [keys subarrayWithRange:NSMakeRange(0, MIN(keys.count, 25))])
            printf("%5d  %s  (e.g. %s)\n", reasons[k].intValue, k.UTF8String, example[k].UTF8String);
        if (archive && !archive_existed) {
            if (![archive serializeToURL:[NSURL fileURLWithPath:@(archive_path)] error:&err])
                fprintf(stderr, "archive serialize: %s\n", err.localizedDescription.UTF8String);
            else printf("archive written\n");
        }
    }
    return 0;
}
