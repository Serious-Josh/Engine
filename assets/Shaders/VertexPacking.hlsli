#ifndef ENGINE_VERTEX_PACKING
#define ENGINE_VERTEX_PACKING

// The directions of a PackedVertex (Vertex.h): octahedral, 16 bits each for a normal; 16 and 15 bits and the bitangent's sign
// for a tangent. An X of -32768 is a direction of length 0.

float3 DecodeVertexDirection(float2 octahedral)
{
    float3 direction = float3(octahedral, 1.0f - abs(octahedral.x) - abs(octahedral.y));
    const float fold = saturate(-direction.z);
    direction.x += direction.x >= 0.0f ? -fold : fold;
    direction.y += direction.y >= 0.0f ? -fold : fold;
    return normalize(direction);
}

float3 DecodeVertexNormal(uint packed)
{
    const int2 value = int2(asint(packed << 16u) >> 16, asint(packed) >> 16);
    return value.x == -32768 ? float3(0.0f, 0.0f, 0.0f) : DecodeVertexDirection(float2(value) / 32767.0f);
}

float4 DecodeVertexTangent(uint packed)
{
    const int2 value = int2(asint(packed << 16u) >> 16, asint(packed << 1u) >> 17);
    const float3 direction = value.x == -32768 ? float3(0.0f, 0.0f, 0.0f) :
        DecodeVertexDirection(float2(value) / float2(32767.0f, 16383.0f));
    return float4(direction, (packed >> 31u) != 0u ? -1.0f : 1.0f);
}

uint EncodeVertexNormal(float3 normal)
{
    const float3 direction = normal / (abs(normal.x) + abs(normal.y) + abs(normal.z));
    const float2 outside = float2(direction.x >= 0.0f ? 1.0f - abs(direction.y) : abs(direction.y) - 1.0f,
        direction.y >= 0.0f ? 1.0f - abs(direction.x) : abs(direction.x) - 1.0f);
    const int2 value = int2(round((direction.z >= 0.0f ? direction.xy : outside) * 32767.0f));
    return (asuint(value.x) & 0xFFFFu) | (asuint(value.y) << 16u);
}

#endif
