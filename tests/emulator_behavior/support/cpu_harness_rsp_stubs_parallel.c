/* paraLLEl-RSP's plugin entry points as no-ops, for harness tests that do
 * not link it (see cpu_harness.c). Keep every paraLLEl-RSP symbol plugin.c
 * names here, and nothing else: the linker takes this file whole or not at
 * all. */
#define STUB(name) int name(void) { return 0; }
STUB(parallelRSPSetState) STUB(parallelRSPRomClosed) STUB(parallelRSPPluginGetVersion)
STUB(parallelRSPInitiateRSP) STUB(parallelRSPGetState) STUB(parallelRSPDoRspCycles)
STUB(parallelRSPRunSlice) STUB(parallelRSPIMEMChanged) STUB(parallelRSPRunPrivate)
STUB(parallelRSPSetStallTiming) STUB(parallelRSPRunSliceAhead) STUB(parallelRSPSettle)
