/* compiled from the 3DS build under its own name; DrawOTag timed for the profile (host_3ds.c) */
#include <3ds.h>
#define DrawOTag DrawOTagUntimed
#include "../platform/psx/libgpu.c"
#undef DrawOTag

double n3dsTimeOt;   /* seconds in DrawOTag: walking the tables, decoding the packets, and rasterizing (gpu) */
void DrawOTag(u_long *p);
void DrawOTag(u_long *p)
{
    u64 t0 = svcGetSystemTick();
    DrawOTagUntimed(p);
    n3dsTimeOt += (double)(svcGetSystemTick() - t0) / SYSCLOCK_ARM11;
}
