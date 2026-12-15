/* WipEout XL 3DS port: the few SDL3 utility calls the PS1 libraries make, on libctru. Not SDL. */
#ifndef N3DS_SDL_SHIM_H
#define N3DS_SDL_SHIM_H
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <math.h>
#include <3ds/types.h>
#include <3ds/svc.h>
#include <3ds/os.h>

static inline uint64_t SDL_GetTicksNS(void) {
	return (uint64_t)((double)svcGetSystemTick() * (1e9 / (double)SYSCLOCK_ARM11));
}
static inline void SDL_DelayPrecise(uint64_t ns) { if (ns) svcSleepThread((s64)ns); }
static inline void SDL_Delay(uint32_t ms) { svcSleepThread((s64)ms * 1000000LL); }
static inline const char *SDL_getenv(const char *name) { (void)name; return NULL; }
#define SDL_atoi atoi
#define SDL_sscanf sscanf
#define SDL_roundf roundf
#define SDL_realloc realloc
#define SDL_malloc malloc
#define SDL_free free
#define SDL_max(a, b) ((a) > (b) ? (a) : (b))
#define SDL_min(a, b) ((a) < (b) ? (a) : (b))
#include <string.h>
#include <strings.h>
#include <stdbool.h>
#include <ctype.h>
#define SDL_arraysize(a) (sizeof(a) / sizeof((a)[0]))
#define SDL_calloc calloc
#define SDL_clamp(x, a, b) (((x) < (a)) ? (a) : (((x) > (b)) ? (b) : (x)))
#define SDL_floor floor
#define SDL_floorf floorf
#define SDL_strcasecmp strcasecmp
#define SDL_strncasecmp strncasecmp
#define SDL_snprintf snprintf
#define SDL_vsnprintf vsnprintf
#define SDL_strlen strlen
#define SDL_strcmp strcmp
#define SDL_strncmp strncmp
#define SDL_strchr strchr
#define SDL_strrchr strrchr
#define SDL_strstr strstr
#define SDL_memcpy memcpy
#define SDL_memset memset
#define SDL_memcmp memcmp
#define SDL_atof atof
#define SDL_strtol strtol
#define SDL_atan2f atan2f
#define SDL_cosf cosf
#define SDL_sinf sinf
#define SDL_sqrtf sqrtf
#define SDL_fabsf fabsf
#define SDL_abs abs
#define SDL_tolower tolower
#define SDL_toupper toupper
#define SDL_qsort qsort
#define SDL_lround lround
#define SDLCALL
#define SDL_Log(...) (printf(__VA_ARGS__), printf("\n"))
static inline size_t SDL_strlcpy(char *dst, const char *src, size_t size) {
	size_t n = strlen(src);
	if (size) { size_t c = n < size - 1 ? n : size - 1; memcpy(dst, src, c); dst[c] = 0; }
	return n;
}
/* the host's data folder: settings, saves */
static inline char *SDL_GetPrefPath(const char *org, const char *app) {
	(void)org; (void)app;
	return strdup("sdmc:/3ds/wipeoutxl/");
}
static inline void *SDL_LoadFile(const char *path, size_t *size) {
	FILE *f = fopen(path, "rb");
	long n;
	char *data;
	if (!f) return NULL;
	fseek(f, 0, SEEK_END);
	n = ftell(f);
	fseek(f, 0, SEEK_SET);
	data = malloc((size_t)n + 1);
	if (data && fread(data, 1, (size_t)n, f) != (size_t)n) { free(data); data = NULL; }
	fclose(f);
	if (data) { data[n] = 0; if (size) *size = (size_t)n; }
	return data;
}
static inline bool SDL_SaveFile(const char *path, const void *data, size_t size) {
	FILE *f = fopen(path, "wb");
	bool ok;
	if (!f) return false;
	ok = fwrite(data, 1, size, f) == size;
	fclose(f);
	return ok;
}
typedef struct SDL_Window SDL_Window;
typedef union SDL_Event SDL_Event;
#endif
