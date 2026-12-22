/* SPDX-License-Identifier: GPL-2.0-or-later */
// The PPU slice accepted here implements a 5x5 max pool with stride 1
// over a 20x20x256 byte tensor. The driver owns the FE register layout.
// The executable is taken from the approved file only after a separate
// program digest check. Both relocation targets are in the scratch pool.
static bool PoolAddress(const uint8_t *fix, uint32_t field, uint32_t pool, uint32_t *address)
{
    const uint32_t add = VipNbgU32(fix+16);
    if (VipNbgU32(fix) || VipNbgU32(fix+4) != field || VipNbgU32(fix+8) != 3 ||
        VipNbgU32(fix+12) != 0xffffffffu || VipNbgU32(fix+20) ||
        (add & 63u) || add > pool || pool-add < 102400u) return false;
    *address = VIP_LARGE_VA+VIP_LARGE_POOL+add;
    return true;
}

static bool EmitPool(SECTION state, const uint8_t *fix, uint32_t pool,
                     uint8_t *arena, uint32_t *used)
{
    // LOAD_STATE indices use dword units in the FE stream.
    static const uint32_t prefix[] = {
        0x08015580,2,0x08010e02,0x701,0x48000000,0x701
    };
    static const uint32_t body[] = {
        0x0804d800,0,20,0x00140014,0x444051f0,0x18000000,
        0x0804d804,400,256,0x10da10b0,0,0x18000000,
        0x0804d808,0,20,0x00140014,0x444051f0,0x18000000,
        0x0804d80c,400,256,0x10da10b0,0,0x18000000,
        0x0801d810,2,0x0801d811,2,0x0801d812,20,
        0x080102a4,0,0x08010420,0,0x08010416,0,0x08010409,0,
        0x0801d814,0x98765432,0x0801d815,0x10fedcba,
        0x0801021f,0,0x08010424,25,0x0801040a,0,0x08015580,2,
        0x0801021a,1,0x08010425,24,0x08010427,0,0x08030402,0x1f01,8,0xf00,
        0x08010228,0,0x0801028c,256,0x08010e07,0,0x0801040c,0,
        0x0801020c,0x0f3f0000,0x08010201,1,0x080102aa,0,
        0x08010e22,0x007f0000,0x08010412,0,0x08010e27,0,
        0x08010240,0x03000003,0x08010249,0,0x0801022e,128,0x08010247,4,
        0x0801024b,0,0x0801024d,0,0x0801024f,0,
        0x08010256,8,0x08010257,20,0x08010258,1,
        0x08060250,0,0,63,3,0,3,0x18000000,
        0x08010248,0xbadabeeb,0x08010e03,0x24,
        0x08010e02,0x701,0x48000000,0x701
    };
    const uint32_t pre = state.Bytes == sizeof(body) + sizeof(prefix) ? (uint32_t)sizeof(prefix) : 0;
    uint32_t src, dst;
    if (state.Bytes != pre+sizeof(body) ||
        *used > VIP_LARGE_CODE-128u-state.Bytes ||
        (pre && memcmp(state.Data,prefix,pre)) || memcmp(state.Data+pre,body,sizeof(body)) ||
        VipNbgU32(fix) || VipNbgU32(fix+4) != pre+188u || VipNbgU32(fix+8) ||
        VipNbgU32(fix+12) != 0xffffffffu || VipNbgU32(fix+16) || VipNbgU32(fix+20) ||
        !PoolAddress(fix+40,pre+4u,pool,&src) || !PoolAddress(fix+80,pre+52u,pool,&dst) ||
        (src < dst ? dst-src : src-dst) < 102400u) return false;
    if (arena) {
        if (pre) memcpy(arena+*used,prefix,pre);
        uint32_t *words = (uint32_t *)(arena+*used+pre);
        memcpy(words,body,sizeof(body));
        words[1] = src;
        words[13] = dst;
        words[47] = VIP_LARGE_VA + VIP_LARGE_CODE;
    }
    *used += state.Bytes;
    return true;
}

bool VipNbgPrepareLarge(const uint8_t *p, size_t len, uint32_t cid, uint8_t *arena,
                        VIP_NBG_INFO *out, VIP_NBG_PROGRAM_CHECK check)
{
    VIP_NBG_INFO info;
    if (!out || !VipNbgReadInfo(p,len,&info) || !info.Large || cid != 0x1000003bu ||
        info.Target != cid || info.Operations < 2 || ((VipNbgU32(p+92)>>2)&3u) != 1 ||
        p[100] != 1 || VipNbgU32(p+352) != 64 || VipNbgU32(p+356) ||
        VipNbgU32(p+360) || VipNbgU32(p+364) || VipNbgU32(p+368)) return false;
    const SECTION ops = Section(p,3), nn = Section(p,6), shaders = Section(p,8), rel = Section(p,9);
    const SECTION code = Section(p,18), states = Section(p,20), constants = Section(p,22);
    const SECTION data = Section(p,23), programs = Section(p,24), index = Section(p,26);
    const uint32_t ppus = shaders.Bytes/8u;
    if (shaders.Bytes%8u || ppus >= info.Operations-1u || ppus > 64 || programs.Bytes != shaders.Bytes ||
        nn.Bytes != (info.Operations-1u-ppus)*192u || nn.Bytes > VIP_NBG_COEFF-VIP_NBG_DESC ||
        index.Bytes != info.Operations*8u || rel.Bytes < 40 || rel.Bytes%40 ||
        constants.Bytes%8 || data.Bytes > VIP_LARGE_INPUT-VIP_NBG_COEFF ||
        Section(p,7).Bytes || Section(p,11).Bytes || VipNbgU32(ops.Data) != 0xffff ||
        VipNbgU32(ops.Data+16) || VipNbgU32(ops.Data+20) != 1) return false;
    for (uint32_t i = 0; i < constants.Bytes/8; ++i) {
        SECTION c;
        if (!Subrange(constants,data,i,&c) || ((c.Data-data.Data)&63)) return false;
    }
    SECTION program = {0};
    for (uint32_t i = 0; i < ppus; ++i) {
        SECTION part;
        if (VipNbgU32(shaders.Data+i*8) != i || VipNbgU32(shaders.Data+i*8+4) ||
            !Subrange(programs,code,i,&part) || part.Bytes != 400 ||
            (i && memcmp(part.Data,program.Data,part.Bytes))) return false;
        program = part;
    }
    if (ppus && (!check || !check(program.Data,program.Bytes))) return false;

    // Relocations for NN/SP descriptors precede a second contiguous
    // list for the PPU, even when the hardware operations interleave.
    const uint32_t entries = rel.Bytes/40u;
    if (entries <= 3u*ppus) return false;
    const uint32_t split = entries - 3u*ppus;
    uint32_t used = 0, next = 1, nnId = 0, ppuId = 0, gotIn = 0, gotOut = 0;
    bool ended = true;
    for (uint32_t i = 1; i < info.Operations; ++i) {
        const uint8_t *op = ops.Data+32*i;
        const uint32_t type = VipNbgU32(op), id = VipNbgU32(op+4);
        const uint32_t pos = VipNbgU32(op+16), n = VipNbgU32(op+20);
        SECTION state;
        if (VipNbgU32(op+12) != i || !Subrange(index,states,i,&state) ||
            VipNbgU32(op+8) >= info.Layers) return false;
        if (type == 1) {
            if (!ended || id != ppuId || id >= ppus || pos != split + 3u*id || n != 3 ||
                !EmitPool(state,rel.Data+pos*40,info.PoolBytes,arena,&used)) return false;
            const uint32_t from = VipNbgU32(rel.Data+(pos+1)*40+16);
            const uint32_t to = VipNbgU32(rel.Data+(pos+2)*40+16);
            if (!ppuId) info.PoolStart = from;
            if (from != info.PoolStart+ppuId*102400u || to != from+102400u ||
                (ppuId && info.PoolPrefixBytes+state.Bytes != used)) return false;
            info.PoolPrefixBytes = used;
            info.PoolSteps = ++ppuId;
            continue;
        }
        if ((type != 2 && type != 6) || id != nnId || id >= nn.Bytes/192u ||
            pos != next || !n || n > 6 || next+n > split || state.Bytes < 24) return false;
        const uint8_t *entry = rel.Data+next*40;
        if (VipNbgU32(entry) || VipNbgU32(entry+8) || VipNbgU32(entry+12) ||
            VipNbgU32(entry+16) || VipNbgU32(entry+20) != 1) return false;
        uint32_t desc[48];
        memcpy(desc,nn.Data+192*id,sizeof(desc));
        unsigned seen = 0;
        uint32_t in = 0, outPort = 0, inEnd = 0, outEnd = 0;
        for (unsigned j = 1; j < n; ++j) {
            const uint8_t *fix = entry+j*40;
            if (!Relocate(fix,&info,constants,data,desc,&seen)) return false;
            const uint32_t src = VipNbgU32(fix+8), offset = VipNbgU32(fix+4);
            if (src == 1 || src == 2) {
                const uint32_t bit = 1u << VipNbgU32(fix+12);
                if (offset == 24) in = bit;
                if (offset == 28) outPort = bit;
                if (offset == 84) inEnd = bit;
                if (offset == 76) outEnd = bit;
            }
        }
        if ((seen & 0xc0u) != 0xc0u ||
            ((seen & 2u) && (!(seen & 1u) || ((desc[35]&0x03ffffffu)<<6) <= desc[34])) ||
            (inEnd && inEnd != in) || (outEnd && outEnd != outPort) ||
            (in && (seen & (1u<<21)) && !inEnd) || (outPort && (seen & (1u<<19)) && !outEnd) ||
            ((seen & (1u<<21)) && ((desc[21]&0x03ffffffu)<<6) <= desc[6]) ||
            ((seen & (1u<<19)) && ((desc[19]&0x03ffffffu)<<6) <= desc[7]) ||
            (type == 2 && !PrepareTransfer(desc))) return false;
        gotIn |= in;
        gotOut |= outPort;
        if (arena) memcpy(arena+VIP_NBG_DESC+192*id,desc,sizeof(desc));
        ended = VipNbgU32(state.Data+state.Bytes-8u) == 0x08010429u;
        if (!EmitOperation(state,type == 6,ended,true,VipNbgU32(entry+4),
                           VIP_LARGE_VA+VIP_NBG_DESC+id*192u,arena,&used)) return false;
        next += n;
        ++nnId;
    }
    if (!ended || next != split || ppuId != ppus || nnId != nn.Bytes/192u ||
        gotIn != (1u<<info.Inputs)-1u || gotOut != (1u<<info.Outputs)-1u || !used) return false;
    if (arena) {
        if (data.Bytes) memcpy(arena+VIP_NBG_COEFF,data.Data,data.Bytes);
        if (ppus) memcpy(arena+VIP_LARGE_CODE,program.Data,program.Bytes);
    }
    info.CommandBytes = used;
    info.ImmutableBytes = VIP_NBG_COEFF+data.Bytes;
    *out = info;
    return true;
}
