"""Driver: Parallel Lines (XDK 5849) adapter: entry probes for diagnosis.

Each function in PROBES calls dpl_probe(c, address) on entry (xita_retail/dpl/dpl_lod_hle.c) with the
guest registers as they arrive, then runs its own code unchanged. They are the city renderer's instance
draws (names from tools/match): the batch loops 0x250F80 (0x70-byte instances) and 0x251130 (0xB0-byte),
and the single-instance draws 0x2519C0 / 0x251A20 - to see which callers submit which instance lists in
a frame whose streets go flat (low-detail layer drawn instead of the detailed buildings).
"""
from recompiler.core.hooks import NoGameHooks

PROBES = frozenset({0x00250F80, 0x00251130, 0x002519C0, 0x00251A20,
                    # every path into the draw queue 0x25E570 (decomp session's static analysis): the
                    # renderer vtable 0x2F8E10 +0x38 / +0x3C (models) / +0x44 / +0x48 / +0x50, 0x2524C0 /
                    # 0x2524D0, the queue's feeders 0x25E670 / 0x25EEC0 / 0x25F630, and the model cull 0x251760
                    0x00251B60, 0x00251B00, 0x00251EA0, 0x00252250, 0x00251C80, 0x002524C0, 0x002524D0,
                    0x0025E570, 0x0025E670, 0x0025EEC0, 0x0025F630, 0x00251760,
                    # the world objects' LOD choice 0x231E00 (in the update tick 0x135000), and 0x231760, the
                    # per-part entry of a detailed building (flag in edx)
                    0x00231E00, 0x00135000, 0x00231760})


class DplProbeHooks(NoGameHooks):
    def __init__(self, image):
        self.image = image

    def function_entry(self, address):
        if address in PROBES:
            return [f"    {{ extern void dpl_probe(xctx *, uint32_t); dpl_probe(c, 0x{address:08X}u); }}"]
        return []
