// SPDX-License-Identifier: GPL-3.0-or-later
// GPU time per frame, for probe.log (run 160: the CPU mostly idle, the GL worker waiting for drawables, about
// 30 FPS falling over time). ANGLE offers no GL timer queries, so the measurement sits under it, at Metal:
// -[MTLCommandBuffer commit] of the device's command buffer class gets a completion handler that adds the
// buffer's GPU time (GPUEndTime - GPUStartTime). Buffers can overlap on the GPU; the busy time also counts the
// union of their intervals, which cannot exceed the wall clock.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/runtime.h>
#include <stdatomic.h>
#include <stdio.h>
#include <pthread.h>

static IMP g_commit[2];
static Class g_class[2];
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static double g_sum, g_union, g_last_end, g_max;  // seconds
static unsigned long g_buffers;

static void ub_commit(id self, SEL cmd)
{
    [(id<MTLCommandBuffer>)self addCompletedHandler:^(id<MTLCommandBuffer> cb) {
        const double s = cb.GPUStartTime, e = cb.GPUEndTime;
        if (e <= s || s <= 0) return;
        pthread_mutex_lock(&g_lock);
        g_sum += e - s;
        if (e - s > g_max) g_max = e - s;
        const double from = s > g_last_end ? s : g_last_end;
        if (e > from) g_union += e - from;
        if (e > g_last_end) g_last_end = e;
        ++g_buffers;
        pthread_mutex_unlock(&g_lock);
    }];
    IMP orig = g_commit[0];
    if (g_class[1] && [self isKindOfClass:g_class[1]] && ![self isKindOfClass:g_class[0]]) orig = g_commit[1];
    ((void (*)(id, SEL))orig)(self, cmd);
}

void ub_gpu_timing_install(void)
{
    if (g_commit[0]) return;
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    id<MTLCommandQueue> queue = [device newCommandQueue];
    // ANGLE asks for buffers with unretained references; both kinds are of the device's class.
    id<MTLCommandBuffer> a = [queue commandBuffer], b = [queue commandBufferWithUnretainedReferences];
    Class classes[2] = {[a class], [b class]};
    for (int i = 0; i < 2; i++) {
        if (i == 1 && classes[1] == classes[0]) break;
        Method m = class_getInstanceMethod(classes[i], @selector(commit));
        if (!m) continue;
        g_class[i] = classes[i];
        g_commit[i] = method_setImplementation(m, (IMP)ub_commit);
        fprintf(stderr, "UB_UNITY gpu timing: -[%s commit] measured\n", class_getName(classes[i]));
    }
}

// Since the last call: GPU busy time (union of intervals), summed buffer time, the longest buffer, buffers.
void ub_gpu_timing_take(double *busy_ms, double *sum_ms, double *max_ms, unsigned long *buffers)
{
    pthread_mutex_lock(&g_lock);
    *busy_ms = g_union * 1e3;
    *sum_ms = g_sum * 1e3;
    *max_ms = g_max * 1e3;
    *buffers = g_buffers;
    g_union = g_sum = g_max = 0;
    g_buffers = 0;
    pthread_mutex_unlock(&g_lock);
}

// NSProcessInfo.thermalState: 0 nominal, 1 fair, 2 serious, 3 critical (the system throttles from serious on).
int ub_thermal_state(void)
{
    return (int)[NSProcessInfo processInfo].thermalState;
}
