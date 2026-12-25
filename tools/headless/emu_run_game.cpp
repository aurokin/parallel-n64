/* Diagnostic, not for landing. Runs a game without a frontend or a renderer: CPU, RSP and devices as in a session, pressed buttons from a
 * seed, and the RDP's commands read and hashed but not drawn.
 *   emu_run_game ROM [--fields N] [--seed N] [--n64] [--rsp cxd4] [--state FILE] [--log FILE] [--trace] [--save FIELD FILE]
 * --log: per Sync Full three u32: field, commands so far, hash of the command stream so far. */
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include <time.h>
extern "C" {
#include "api/m64p_types.h"
#include "api/callbacks.h"
#include "api/m64p_frontend.h"
#include "main/device.h"
#include "main/machine_time.h"
#include "main/master_clock.h"
#include "main/main.h"
#include "main/rom.h"
#include "main/savestates.h"
#include "plugin/plugin.h"
#if __has_include("ri/rdram_bus.h")
#include "r4300/cpu_time_model.h"

#endif
#include "libretro_memory.h"
#include "ri/rdram_guard.h"
#include "si/eeprom.h"
#include "support/cpu_harness.h"
extern int (*environ_cb)(unsigned, void *);
/* emu_run_game_rdp.cpp */
void rdp_read(const uint8_t *dram, const uint8_t *dmem, uint32_t *start, uint32_t *end, uint32_t *current, uint32_t *status,
	void (*observe)(void *, const uint32_t *), void (*sync)(void *));
#if __has_include("rdp/dpuse.h")
#include "rdp/dpuse.h"
#define HAVE_DPUSE 1
#endif
}
static unsigned fields, limit = 3600, seed = 1, cmds, syncs, lists, last_sync_field, last_cmd_field, save_field, trace;
static unsigned hash = 2166136261u, frozen_fields, vi_changes, vi_last;
static const char *state_path, *save_path;
static FILE *logf;
static mclock_t first_list, field_at;
static unsigned dump_from = ~0u, dump_to; /* Sync Fulls */

static void observe(void *, const uint32_t *w)
{
	static const unsigned len[64] = { 1,1,1,1,1,1,1,1,4,6,12,14,12,14,20,22, 1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1, 1,1,1,1,2,2,1,1,1,1,1,1,1,1,1,1, 1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1 };
	if (rdp_time_enabled()) rdp_time_command(w);
	for (unsigned i = 0; i < 2 * len[(w[0] >> 24) & 63]; i++) hash = (hash ^ w[i]) * 16777619u;
	if (syncs >= dump_from && syncs < dump_to)
	{
		printf("C %u %u", syncs, fields);
		for (unsigned i = 0; i < 2 * len[(w[0] >> 24) & 63]; i++) printf(" %08x", w[i]);
		printf("\n");
	}
	cmds++; last_cmd_field = fields;
}
static void raise_dp(void *)
{
	if (rdp_time_enabled()) rdp_time_sync_full(); /* as rdp.cpp */
	else g_dev.r4300.mi.regs[MI_INTR_REG] |= MI_INTR_DP;
	syncs++; last_sync_field = fields;
	if (getenv("DPF_K")) printf("Y %u %lld %u\n", fields, (long long)master_clock_now(), cmds);
	/* The picture: its first list, when its drawing is over, both from the field's start, in RCP cycles; the work itself; commands. */
	if (getenv("DPF_W")) printf("W %u %lld %lld %llu %u\n", fields, (long long)(first_list - field_at) / 3, (long long)(g_dev.dp.time.busy_until - field_at) / 3,
		(unsigned long long)(g_dev.dp.time.work / 256), cmds);
	first_list = 0;
	if (logf) { uint32_t r[3] = { fields, cmds, hash }; fwrite(r, 4, 3, logf); }
}
/* The renderer's entry points, weak stubs in cpu_harness.c. The RSP plugins copy the list handler when they connect. */
extern "C" int parallelRomOpen(void) { return 1; }
extern "C" void parallelProcessRDPList(void)
{
	uint32_t *d = g_dev.dp.dpc_regs;
	lists++;
	if (!first_list) first_list = master_clock_now();
	if (trace) printf("T %u list %06x-%06x st %x\n", fields, d[DPC_CURRENT_REG], d[DPC_END_REG], d[DPC_STATUS_REG]);
	const bool dumped = syncs >= dump_from && syncs < dump_to;
	const mclock_t now_ = master_clock_now(), before_ = g_dev.dp.time.busy_until;
	const unsigned picture_ = syncs;
	rdp_read((const uint8_t *)g_dev.ri.rdram.dram, (const uint8_t *)g_dev.sp.mem, &d[DPC_START_REG], &d[DPC_END_REG], &d[DPC_CURRENT_REG],
		&d[DPC_STATUS_REG], observe, raise_dp);
	if (rdp_time_enabled()) rdp_time_list_end();
	/* A list: picture, when it came, when the work before it is over, when it is over itself, in master clocks; the VI's origin. */
	if (dumped) printf("L %u %lld %lld %lld %06x\n", picture_, (long long)now_, (long long)before_, (long long)g_dev.dp.time.busy_until, g_dev.vi.regs[VI_ORIGIN_REG]);
}

/* --keys "w2050 A w210 D": wait fields; A, B, S(tart), U, D: held 4 fields, then 26 without. */
static const char *keys;
static std::vector<uint32_t> script;
static void read_keys()
{
	std::string t = keys; t += ' ';
	for (size_t i = 0, j; (j = t.find(' ', i)) != std::string::npos; i = j + 1)
	{
		const std::string k = t.substr(i, j - i);
		if (k.empty()) continue;
		if (k[0] == 'w') { script.insert(script.end(), atoi(k.c_str() + 1), 0u); continue; }
		const uint32_t v = k == "A" ? 0x80 : k == "B" ? 0x40 : k == "S" ? 0x10 : k == "U" ? 80u << 24 : k == "D" ? (uint32_t)(uint8_t)-80 << 24 : 0;
		if (!v) { printf("end: key %s\n", k.c_str()); exit(2); }
		script.insert(script.end(), 4, v); script.insert(script.end(), 26, 0u);
	}
}
/* One controller; seed 0 presses nothing. Start and A by turns, later the stick and the other buttons from the seed. */
extern "C" int egcvip_is_connected(void *opaque, enum pak_type *pak)
{
	const int c = *(int *)opaque;
	*pak = c ? PAK_NONE : PAK_MEM;
	return c == 0;
}
static uint32_t rnd(uint32_t x) { x ^= seed * 0x9e3779b9u; x *= 0x85ebca6bu; x ^= x >> 13; x *= 0xc2b2ae35u; return x ^ x >> 16; }
extern "C" uint32_t egcvip_get_input(void *opaque)
{
	if (*(int *)opaque) return 0;
	if (keys) return fields < script.size() ? script[fields] : 0;
	if (fields < 200 || !seed) return 0;
	const unsigned slot = fields / 24, phase = fields % 24;
	uint32_t v = 0, r = rnd(slot);
	if (phase < 5) v = fields < 1200 ? (slot & 1 ? 0x10 : 0x80) : r % 8 < 3 ? 0x80 : r % 8 < 5 ? 0x20 : r % 8 < 6 ? 0x40 : r % 16 < 7 ? 0x10 : 0x1000;
	if (fields > 1200) { r = rnd(fields / 90 + 100000); v |= (uint32_t)(uint8_t)(int)(r % 121 - 60) << 16 | (uint32_t)(uint8_t)(int)(r / 256 % 121 - 40) << 24; }
	return v;
}

static void on_message(void *, int level, const char *m)
{ if (level <= M64MSG_WARNING || strstr(m, "Starting") || strstr(m, "CountPerOp")) printf("M %s\n", m); }
struct variable { const char *key, *value; };
static int environment(unsigned cmd, void *data)
{
	if ((cmd & 0xffff) != 15) return 0;
	variable *v = (variable *)data;
	if (!strcmp(v->key, "parallel-n64-cpucore")) { v->value = "block_jit"; return 1; }
	return 0;
}
static std::vector<char> slurp(const char *p)
{
	std::vector<char> b; FILE *f = fopen(p, "rb"); if (!f) { perror(p); exit(2); }
	fseek(f, 0, SEEK_END); b.resize(ftell(f)); rewind(f); if (fread(b.data(), 1, b.size(), f) != b.size()) exit(2); fclose(f); return b;
}
static double now() { timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec * 1e-9; }
static void on_field(void)
{
	if (state_path && fields == 2)
	{
		auto s = slurp(state_path);
		const int ok = savestates_load_m64p((unsigned char *)s.data(), s.size());
		printf("state %s\n", ok ? "loaded" : "REFUSED"); if (!ok) { cpu_harness_stop(); return; }
	}
	if (save_path && fields == save_field)
	{
		std::vector<unsigned char> s(savestates_get_m64p_size());
		if (savestates_save_m64p(s.data(), s.size())) { FILE *f = fopen(save_path, "wb"); fwrite(s.data(), 1, s.size(), f); fclose(f); }
	}
	if (g_dev.dp.dpc_regs[DPC_STATUS_REG] & DPC_STATUS_FREEZE) frozen_fields++;
	if (g_dev.vi.regs[VI_ORIGIN_REG] != vi_last) { vi_last = g_dev.vi.regs[VI_ORIGIN_REG]; vi_changes++; }
	if (trace) printf("T %u field pc %08x sp %x dp %x mi %x\n", fields, *r4300_pc(), g_dev.sp.regs[SP_STATUS_REG], g_dev.dp.dpc_regs[DPC_STATUS_REG], g_dev.r4300.mi.regs[MI_INTR_REG]);
	field_at = master_clock_now();
	if (syncs >= dump_from && syncs < dump_to) printf("F %u %lld\n", fields, (long long)field_at);
	if (++fields >= limit) cpu_harness_stop();
}
int main(int argc, char **argv)
{
	const char *rom = nullptr; int n64 = 0; enum rsp_plugin_type which = RSP_PARALLEL;
	for (int i = 1; i < argc; i++)
	{
		std::string a = argv[i];
		if (a == "--n64") n64 = 1;
		else if (a == "--trace") trace = 1;
		else if (a == "--keys") { keys = argv[++i]; read_keys(); }
		else if (a == "--fields") limit = atoi(argv[++i]);
		else if (a == "--seed") seed = atoi(argv[++i]);
		else if (a == "--rsp") which = !strcmp(argv[++i], "cxd4") ? RSP_CXD4 : RSP_PARALLEL;
		else if (a == "--dump") { dump_from = atoi(argv[++i]); dump_to = dump_from + atoi(argv[++i]); }
		else if (a == "--state") state_path = argv[++i];
		else if (a == "--log") logf = fopen(argv[++i], "wb");
		else if (a == "--save") { save_field = atoi(argv[++i]); save_path = argv[++i]; }
		else rom = argv[i];
	}
	auto image = slurp(rom);
	environ_cb = environment;
	setvbuf(stdout, NULL, _IOLBF, 0);
	CoreStartup(0x020101, ".", ".", (void *)"Core", on_message, nullptr, nullptr);
	if (CoreDoCommand(M64CMD_ROM_OPEN, image.size(), image.data())) { printf("end: ROM refused\n"); return 2; }
	CoreDoCommand(M64CMD_ROM_GET_HEADER, sizeof(ROM_HEADER), &ROM_HEADER);
	memset(saved_memory.sram, 0xff, sizeof(saved_memory.sram));
	memset(saved_memory.eeprom, 0xff, sizeof(saved_memory.eeprom));
	memset(saved_memory.flashram, 0xff, sizeof(saved_memory.flashram));
	struct device_time_switches sw = accurate_timing_switches(n64, NULL, NULL, NULL);
#if __has_include("ri/rdram_bus.h")
	{ /* as libretro.c's apply_cpu_time_switch */
		char text[1024];
		if (!cpu_time_configure(cpu_time_resolve(getenv("PARALLEL_N64_CPU_TIME"), sw.cpu_time), text, sizeof(text))) { printf("end: cost model: %s\n", text); return 2; }
		printf("M cost model %s\n", cpu_time_settings.requested ? "Starting" : "off");
	}
#endif
	machine_time_apply(&g_dev, &sw);
	rdram_guard_set_enabled(g_dev.sp.timeslice);
	plugin_connect_all(which);
	if (CoreDoCommand(M64CMD_EXECUTE, 0, NULL)) { printf("end: main_init failed\n"); return 2; }
	cpu_harness_set_frame_hook(on_field);
	const double t = now();
	main_pre_run();
	main_run();
#ifdef HAVE_DPUSE
	dpuse_print();
#endif
	if (logf) fclose(logf);
	printf("end: %s %s fields %u syncs %u cmds %u lists %u hash %08x lastsync %u lastcmd %u frozen %u flips %u sp %x dp %x pc %08x sec %.1f\n",
		n64 ? "n64" : "full", which == RSP_CXD4 ? "cxd4" : "par", fields, syncs, cmds, lists, hash, last_sync_field, last_cmd_field, frozen_fields, vi_changes,
		g_dev.sp.regs[SP_STATUS_REG], g_dev.dp.dpc_regs[DPC_STATUS_REG], *r4300_pc(), now() - t);
	fflush(stdout); _Exit(0);
}
