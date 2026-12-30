#include "cpu.h"
#include <bit>

uint32_t page_0059b000(Cpu& c, uint32_t pc);
uint32_t page_0059e000(Cpu& c, uint32_t pc);

namespace
{
// The route search walks an octree. A node has a parent followed by
// eight child indices, leaves have 8 x 8 columns of occupancy bits.
// Ascend only to the common ancestor of the old and new coordinates.
uint32_t neighbour(Cpu& c, uint32_t tree, uint32_t node, uint32_t levels, uint32_t x, uint32_t y, uint32_t z)
{
    for (uint32_t i = 0; i < levels; ++i)
        node = tree + 22 * c.rd16(node + 4);
    while (levels)
    {
        const uint32_t child = ((x >> levels) & 1) | ((y >> levels) & 2) | ((z >> levels) & 4);
        node = tree + 22 * c.rd16(node + 6 + child * 2);
        --levels;
    }
    return node;
}

// 0x59b120 moves by one search step and tests the destination leaf.
// Keep the guest's stack scratch and let the translated epilogue set flags.
uint32_t step_leaf(Cpu& c)
{
    const uint32_t cursor = c.r[1], grid = c.rd32(cursor), step = c.rd32(c.r[4] + 4);
    if (c.rd32(grid + 0x47) > 31)
        return page_0059b000(c, 0x59b120);
    const uint32_t sp = c.r[4] - 0x24;
    c.wr32(sp, c.r[7]);
    c.wr32(sp + 4, c.r[6]);
    c.wr32(sp + 8, c.r[5]);
    c.wr32(sp + 12, c.r[3]);
    const uint16_t old_x = c.rd16(cursor + 0x18), old_y = c.rd16(cursor + 0x1a), old_z = c.rd16(cursor + 0x1c);
    const uint16_t x = old_x + c.rd16(step), y = old_y + c.rd16(step + 2), z = old_z + c.rd16(step + 4);
    c.wr16(sp + 0x1c, x);
    c.wr16(sp + 0x1e, y);
    c.wr16(sp + 0x20, z);
    const uint32_t changed = (((x ^ old_x) | (y ^ old_y)) >> 3) | (z ^ old_z);
    const uint32_t high = ((c.r[0] ^ c.rd32(sp + 0x1e)) | (c.r[6] ^ c.rd32(sp + 0x20))) & 0xffff0000;
    c.wr32(sp + 0x10, high | changed);
    const uint32_t leaves = c.rd32(grid + 0x59);
    uint16_t leaf = c.rd16(cursor + 0x16);
    if (changed)
    {
        const uint32_t tree = c.rd32(grid + 0x53);
        const uint32_t node = tree + 22 * c.rd16(leaves + 12 * leaf + 4);
        const uint16_t a = x >> 3, b = y >> 2, d = z << 2;
        c.wr16(sp + 0x1c, a);
        c.wr16(sp + 0x1e, b);
        c.wr16(sp + 0x20, d);
        const uint32_t levels = std::bit_width(changed >> 1);
        if (levels)
        {
            c.wr32(sp + 0x10, a);
            c.wr32(sp + 0x14, b);
            c.wr32(sp + 0x18, d);
        }
        const uint32_t parent = neighbour(c, tree, node, levels, a, b, d);
        leaf = c.rd16(parent + 6 + 2 * ((a & 1) | (b & 2) | (d & 4)));
    }
    c.wr16(cursor + 0x18, x);
    c.wr16(cursor + 0x1a, y);
    c.wr16(cursor + 0x1c, z);
    const uint32_t record = leaves + 12 * leaf;
    const uint32_t column = c.rd16(record + 6);
    c.r[2] = cursor;
    c.r[1] = record;
    c.r[0] = grid & 0xffff0000;
    if (column)
    {
        const uint32_t planes = c.rd32(grid + 0x47);
        const uint32_t bit = (x & 7) + 8 * (y & 7) + 64 * (planes - 1);
        uint32_t data = c.rd32(grid + 0x71) + (c.rd16(grid + 0x29) * column + (int32_t(bit) >> 5)) * 4;
        c.r[1] = bit & 31;
        uint32_t value = 0;
        for (uint32_t i = 0; i < planes; ++i, data -= 8)
            value = value * 2 | ((c.rd32(data) >> c.r[1]) & 1);
        c.r[0] = data & 0xffff0000;
        if (value)
            c.r[0] |= leaf;
    }
    c.wr16(cursor + 0x16, uint16_t(c.r[0]));
    c.r[4] = sp + 16;
    return page_0059b000(c, 0x59b2e8);
}

// 0x59b2f0 steps at the cursor's current node scale. The row stride
// and height in the search record need not be the same.
uint32_t step_node(Cpu& c)
{
    const uint32_t cursor = c.r[1], grid = c.rd32(cursor), step = c.rd32(c.r[4] + 4);
    const uint32_t sp = c.r[4] - 0x28;
    const uint32_t type = c.rd8(cursor + 0x20);
    if (type != 1 && type != 2)
        return page_0059b000(c, 0x59b2f0);
    c.wr32(sp, c.r[7]);
    c.wr32(sp + 4, c.r[6]);
    c.wr32(sp + 8, c.r[5]);
    c.wr32(sp + 12, c.r[3]);
    const uint32_t scale = c.rd32(grid + 0x37) - c.rd32(cursor + 0x12);
    const uint16_t x = c.rd16(cursor + 0x18) >> ((scale + 2) & 31);
    const uint16_t y = c.rd16(cursor + 0x1a) >> ((scale + 2) & 31);
    const uint16_t z = c.rd16(cursor + 0x1c) >> ((scale - 1) & 31);
    const uint16_t nx = x + c.rd16(step), ny = y + c.rd16(step + 2), nz = z + c.rd16(step + 4);
    c.wr16(sp + 0x1c, uint16_t(scale - 1));
    c.wr16(sp + 0x14, z);
    c.wr16(sp + 0x20, nx);
    c.wr16(sp + 0x22, ny);
    c.wr16(sp + 0x24, nz);
    const uint32_t high = ((c.rd32(sp + 0x24) ^ c.rd32(sp + 0x14)) | ((z ^ nz) << 16)) & 0xffff0000;
    const uint32_t changed = ((x ^ nx) | (y ^ ny) | (z ^ nz)) >> 1;
    c.wr32(sp + 0x10, high | changed);
    const uint32_t tree = c.rd32(grid + 0x53), index = c.rd16(cursor + 0x16);
    const uint32_t row = type == 1 ? tree + 22 * index : c.rd32(grid + 0x59) + 12 * index;
    const uint32_t node = tree + 22 * c.rd16(row + 4);
    const uint16_t a = nx, b = ny << 1, d = nz << 2;
    c.wr16(sp + 0x22, b);
    c.wr16(sp + 0x24, d);
    const uint32_t levels = std::bit_width(changed);
    if (levels)
    {
        c.wr32(sp + 0x10, a);
        c.wr32(sp + 0x18, b);
    }
    const uint32_t parent = neighbour(c, tree, node, levels, a, b, d);
    c.r[1] = (a & 1) | (b & 2) | (d & 4);
    c.r[0] = cursor;
    c.r[2] = parent;
    c.r[4] = sp;
    return page_0059b000(c, 0x59b451);
}
}

uint32_t navigation_page(Cpu& c, uint32_t pc)
{
    if (pc == 0x59b120)
        return step_leaf(c);
    if (pc == 0x59b2f0)
        return step_node(c);
    return page_0059b000(c, pc);
}

// 0x59e190 calls the two step routines above. Keep the original dispatch
// boundaries so the scheduler can still yield during a long route search.
uint32_t route_page(Cpu& c, uint32_t pc)
{
    if (pc == 0x59e190)
    {
        const uint32_t direction = c.rd32(c.r[4] + 12);
        if (direction >= 10)
            return page_0059e000(c, pc);
        const uint32_t cursor = c.rd32(c.r[4] + 8);
        c.push32(c.r[1]);
        c.push32(c.r[3]);
        c.push32(c.r[5]);
        c.push32(c.r[6]);
        c.push32(c.r[7]);
        c.r[5] = c.r[1];
        c.r[6] = c.r[1] = cursor;
        const uint32_t step = 0x6946b4 + direction * 6;
        c.zf = c.rd8(cursor + 0x20) == 3;
        c.r[0] = c.zf ? step : direction;
        c.r[2] = c.zf ? direction * 3 : step;
        c.push32(step);
        c.push32(c.zf ? 0x59e1e4 : 0x59e1f8);
        return c.zf ? 0x59b120 : 0x59b2f0;
    }
    // Most visits are to existing records. Keep first-time allocation,
    // score comparison and insertion into the open list in the original.
    if ((pc == 0x59e1e4 || pc == 0x59e1f8) && uint16_t(c.r[0]))
    {
        const uint32_t cursor = c.r[6], grid = c.rd32(cursor);
        const uint32_t index = c.rd16(cursor + 0x16);
        const uint32_t type = c.rd8(cursor + 0x20);
        if (type >= 1 && type <= 3)
        {
            const uint32_t record = type == 1 ? c.rd32(grid + 0x53) + 22 * index : c.rd32(grid + 0x59) + 12 * index;
            const uint32_t base = c.rd16(record + (type == 3 ? 10 : 2));
            if (base)
            {
                c.cf = c.of = c.af = 0;
                c.sf = (c.r[0] >> 15) & 1;
                c.pf = parity(c.r[0]);
                c.r[0] = record;
                c.r[1] = grid;
                c.r[2] = ((type == 1 ? c.r[2] : c.rd32(grid + 0x59)) & 0xffff0000) | base;
                if (type == 3)
                {
                    c.r[1] = c.rd8(cursor + 0x1a) & 7;
                    c.r[2] = uint16_t(base + (c.rd8(cursor + 0x18) & 7) + c.r[1] * 8);
                }
                return page_0059e000(c, 0x59e2f9);
            }
        }
    }
    return page_0059e000(c, pc);
}
