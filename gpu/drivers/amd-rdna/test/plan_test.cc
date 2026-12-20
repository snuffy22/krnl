// The support check can lend a draw plan only to its immediate marked draw.
// SPDX-License-Identifier: GPL-2.0-only
#include "host_alloc.h"
#include "drivers/amd-rdna/rdna_pipe3d.cc"

#include <cassert>

int main() {
    using namespace fb::rdna;
    Device dev{};
    P::Texture t{};
    t.target = abi::PipeTexTarget::k2D;
    t.fmt = abi::PipeFmt::kZ24UnormS8Uint;
    t.width = 1024, t.height = 256, t.depth = 1, t.samples = 4, t.levels = 1;
    t.use = abi::kTexUseSampled | abi::kTexUseTarget;
    assert(pipe_tex_size(&dev.base, t)); // 4 MiB still uses native tiles
    t.width = 8200, t.height = 64;
    assert(!pipe_tex_size(&dev.base, t));
    t.width = 4100, t.samples = 8;
    assert(!pipe_tex_size(&dev.base, t));
    t.use = abi::kTexUseTarget;
    assert(pipe_tex_size(&dev.base, t)); // render-only depth stays native
    t.use |= abi::kTexUseSampled;
    t.fmt = abi::PipeFmt::kR8G8B8A8Unorm;
    assert(pipe_tex_size(&dev.base, t)); // color stays native

    P::State a, b;
    P::Draw dr;
    Plan out;
    PendingPlan pending{&a, Plan{.width = 128}};

    dr.supported = true;
    assert(pending.take(a, dr, out) && out.width == 128);
    assert(!pending.take(a, dr, out));

    pending.state = &a;
    dr.supported = false; // queries changed, or a separate draw after a probe
    assert(!pending.take(a, dr, out));
    dr.supported = true;
    assert(!pending.take(a, dr, out));

    pending.state = &a;
    assert(!pending.take(b, dr, out));
    assert(!pending.take(a, dr, out));
}
