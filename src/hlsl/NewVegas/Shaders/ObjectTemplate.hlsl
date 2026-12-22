// Dispatcher for ObjectTemplate.hlsl (split into cohesive Object* includes).
// outer-lod-clip v2: bump template mtime/hash so cached SLS20xx.pso rebuild with circular IGN horizon dither.
#include "includes/ObjectCommon.hlsl"

#ifdef VS
    #include "includes/ObjectVertex.hlsl"
#elif defined(PS) && (!defined(LIGHTS) || LIGHTS < 4)
    #include "includes/ObjectPixelForward.hlsl"
#elif defined(PS) && LIGHTS >= 4
    #include "includes/ObjectPixelManyLights.hlsl"
#endif
