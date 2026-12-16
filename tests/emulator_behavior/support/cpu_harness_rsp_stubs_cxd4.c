/* CXD4's plugin entry points as no-ops, for harness tests that do not link
 * CXD4 (see cpu_harness.c). Keep every CXD4 symbol plugin.c names here, and
 * nothing else: the linker takes this file whole or not at all. */
#define STUB(name) int name(void) { return 0; }
STUB(cxd4SetState) STUB(cxd4RomClosed) STUB(cxd4PluginGetVersion)
STUB(cxd4InitiateRSP) STUB(cxd4GetState) STUB(cxd4DoRspCycles)
STUB(cxd4_run_slice) STUB(cxd4_set_stall_timing)
