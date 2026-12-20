#ifndef ENGINE_MATERIAL_ROW_CHANNEL
#define ENGINE_MATERIAL_ROW_CHANNEL

// Streaming phase 1 (p1-03): the material table row in the G-buffer surface target's fp16 w channel. Rows up to 2048 are
// stored as their value, as before; fp16 has no odd integers past 2048, so later rows continue with the next fp16 bit patterns
// (row 2049 is stored as 2050, 2050 as 2052, ...). Every stored value is an integer, and every row up to 7167 has its own value
// (the material table holds 4096). Two stored values are equal exactly when their rows are.
// A PSR-replaced pixel stores the negated encoding of row + 1.
static const uint MATERIAL_ROW_VALUE_LIMIT = 2048u;
static const uint MATERIAL_ROW_VALUE_LIMIT_BITS = 0x6800u; // fp16 2048
static const uint MATERIAL_ROW_NONE = 0xFFFFFFFFu;

float MaterialRowEncode(uint row)
{
    return row <= MATERIAL_ROW_VALUE_LIMIT ? float(row) :
        f16tof32(MATERIAL_ROW_VALUE_LIMIT_BITS + (row - MATERIAL_ROW_VALUE_LIMIT));
}

// The row of a stored value; MATERIAL_ROW_NONE for a negative (replaced), fractional or non-finite one.
uint MaterialRowDecode(float stored)
{
    if(!isfinite(stored) || !(stored >= 0.0f) || stored != floor(stored))
    {
        return MATERIAL_ROW_NONE;
    }

    return stored <= float(MATERIAL_ROW_VALUE_LIMIT) ? uint(stored) :
        MATERIAL_ROW_VALUE_LIMIT + (f32tof16(stored) - MATERIAL_ROW_VALUE_LIMIT_BITS);
}

#endif
