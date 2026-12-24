/* Validate the exact instruction word on every fetch. All IMEM writers,
 * including in-task DMA and savestate loads, are observed without write hooks.
 * Cached labels and vector operands are reused only for that same word. */
#if (defined(__GNUC__) || defined(__clang__)) && defined(EMULATE_STATIC_PC) && \
    !defined(CXD4_PORTABLE_DISPATCH)
#define CXD4_PREDECODE
#define RSP_CASE(op) rsp_op_##op:
#if (defined(__x86_64__) || defined(__i386__)) && !defined(__clang__) && \
    !defined(SP_EXECUTE_LOG)
/* Threaded dispatch. Each handler fetches the next instruction and jumps to
 * its handler itself, so every handler has its own indirect jump and the
 * branch predictor learns which handler follows which. With the one shared
 * dispatch jump it missed most transitions, and how often depended on how the
 * compiler laid out the loop: e8c0e4cc and 0139fbdb cost 9-16% at 1x that way
 * without executing more RSP instructions (final-20261120 ROUND2.md, part B).
 *
 * GCC factors every computed goto into one shared jump, so the per-handler
 * jump is an asm goto, which the compiler treats as an ordinary branch to the
 * listed labels; the per-site operand stops identical copies from being
 * merged, and notrack matches GCC's own computed gotos. An asm statement takes
 * at most 30 operands, so only the 26 most executed handlers are direct
 * targets (94% of RSP instructions in F3D, F3DEX, F3DZEX and audio tasks);
 * the others go through rsp_cold, and a decode-cache miss through EX, both of
 * which keep the shared jump. Which handler runs is unchanged.
 *
 * Not for Clang: it moves registers on the edges of an asm goto, in blocks of
 * their own, and a jump through a label's address goes past them, so a handler
 * started with garbage in its registers. */
#define CXD4_THREADED_DISPATCH
#ifndef CXD4_SLICE_LOOP
#define RSP_HOT_LABELS \
    rsp_op_000, rsp_op_003, rsp_op_004, rsp_op_005, rsp_op_006, rsp_op_007, \
    rsp_op_010, rsp_op_014, rsp_op_020, rsp_op_022, rsp_op_041, rsp_op_043, \
    rsp_op_044, rsp_op_053, rsp_op_062, rsp_op_072, \
    rsp_vector_020, rsp_vector_024, rsp_vector_027, rsp_vector_030, \
    rsp_vector_031, rsp_vector_032, rsp_vector_033, rsp_vector_034, \
    rsp_vector_035, rsp_vector_037, rsp_cold, EX
#define RSP_DISPATCH(target) __asm__ goto ("notrack jmp *%0 # rsp dispatch %1" \
           : : "r" (target), "i" (__LINE__) : : RSP_HOT_LABELS)
#else
/* In sliced code the instruction address is live across dispatch, including
 * branches in delay slots. Let the compiler generate the register moves
 * on every incoming edge to the handler. */
#define RSP_DISPATCH(target) goto *(target)
#endif
#define RSP_NEXT() do { \
        const void *target_; \
        RSP_CHARGE(0, goto RSP_halted_CPU_exit_point); \
        fetched_pc = FIT_IMEM(PC); \
        inst_word = *(pi32)(IMEM + fetched_pc); \
        PC = (PC + 0x004); \
        decoded = &cache[fetched_pc >> 2]; \
        target_ = decoded->word == inst_word ? decoded->fast : NULL; \
        if (target_ == NULL) \
            target_ = &&EX; \
        RSP_DISPATCH(target_); \
        __builtin_unreachable(); \
    } while (0)
#else
#define RSP_NEXT() goto rsp_next_instruction
#endif
#else
#define RSP_CASE(op) case op:
#define RSP_NEXT() break
#endif

/* The last word of IMEM, about to run. Unless it is a delay slot (PC is then
 * the branch's target, which is below 0x1000), PC goes on to 0 with no branch
 * taken: counted here, for a program without any, such as cleared memory. */
#define RSP_COUNT_WRAP() do { \
        if (PC > 0xFFC && (cxd4_task_budget -= 0x1000 / 4) < 0) { \
            PC = fetched_pc; \
            exit_reason = RSP_EXIT_SPENT; \
            goto RSP_halted_CPU_exit_point; \
        } \
    } while (0)

#ifdef CXD4_SLICE_LOOP
static NOINLINE enum rsp_exit run_slice_task(void)
#else
NOINLINE enum rsp_exit run_task(void)
#endif
{
    register u32 PC;
    enum rsp_exit exit_reason = RSP_EXIT_YIELD;
#if defined(CXD4_PREDECODE) || defined(EMULATE_STATIC_PC)
    unsigned int fetched_pc;
#endif
#ifdef CXD4_PREDECODE
#endif

#ifdef CXD4_PREDECODE
    /* A matching word fully determines every cached field, even after an
     * IMEM bank replacement or rebinding IMEM to a different allocation. */
    static struct rsp_decoded cache[1024];
    struct rsp_decoded *decoded;
    static const void *const vector_dispatch[16] = {
        &&rsp_vector_020, &&rsp_vector_021, &&rsp_vector_022, &&rsp_vector_023,
        &&rsp_vector_024, &&rsp_vector_025, &&rsp_vector_026, &&rsp_vector_027,
        &&rsp_vector_030, &&rsp_vector_031, &&rsp_vector_032, &&rsp_vector_033,
        &&rsp_vector_034, &&rsp_vector_035, &&rsp_vector_036, &&rsp_vector_037,
    };
    static const void *const dispatch[64] = {
        &&rsp_op_000, &&rsp_op_001, &&rsp_op_002, &&rsp_op_003, &&rsp_op_004, &&rsp_op_005, &&rsp_op_006, &&rsp_op_007,
        &&rsp_op_010, &&rsp_op_011, &&rsp_op_012, &&rsp_op_013, &&rsp_op_014, &&rsp_op_015, &&rsp_op_016, &&rsp_op_017,
        &&rsp_op_020, &&rsp_reserved, &&rsp_op_022, &&rsp_reserved, &&rsp_reserved, &&rsp_reserved, &&rsp_reserved, &&rsp_reserved,
        &&rsp_reserved, &&rsp_reserved, &&rsp_reserved, &&rsp_reserved, &&rsp_reserved, &&rsp_reserved, &&rsp_reserved, &&rsp_reserved,
        &&rsp_op_040, &&rsp_op_041, &&rsp_reserved, &&rsp_op_043, &&rsp_op_044, &&rsp_op_045, &&rsp_reserved, &&rsp_op_047,
        &&rsp_op_050, &&rsp_op_051, &&rsp_reserved, &&rsp_op_053, &&rsp_reserved, &&rsp_reserved, &&rsp_reserved, &&rsp_reserved,
        &&rsp_reserved, &&rsp_reserved, &&rsp_op_062, &&rsp_reserved, &&rsp_reserved, &&rsp_reserved, &&rsp_reserved, &&rsp_reserved,
        &&rsp_reserved, &&rsp_reserved, &&rsp_op_072, &&rsp_reserved, &&rsp_reserved, &&rsp_reserved, &&rsp_reserved, &&rsp_reserved,
    };
#ifdef CXD4_THREADED_DISPATCH
    static const void *const hot_vector_dispatch[16] = {
        &&rsp_vector_020, &&rsp_cold, &&rsp_cold, &&rsp_cold,
        &&rsp_vector_024, &&rsp_cold, &&rsp_cold, &&rsp_vector_027,
        &&rsp_vector_030, &&rsp_vector_031, &&rsp_vector_032, &&rsp_vector_033,
        &&rsp_vector_034, &&rsp_vector_035, &&rsp_cold, &&rsp_vector_037,
    };
    static const void *const hot_dispatch[64] = {
        &&rsp_op_000, &&rsp_cold, &&rsp_cold, &&rsp_op_003, &&rsp_op_004, &&rsp_op_005, &&rsp_op_006, &&rsp_op_007,
        &&rsp_op_010, &&rsp_cold, &&rsp_cold, &&rsp_cold, &&rsp_op_014, &&rsp_cold, &&rsp_cold, &&rsp_cold,
        &&rsp_op_020, &&rsp_cold, &&rsp_op_022, &&rsp_cold, &&rsp_cold, &&rsp_cold, &&rsp_cold, &&rsp_cold,
        &&rsp_cold, &&rsp_cold, &&rsp_cold, &&rsp_cold, &&rsp_cold, &&rsp_cold, &&rsp_cold, &&rsp_cold,
        &&rsp_cold, &&rsp_op_041, &&rsp_cold, &&rsp_op_043, &&rsp_op_044, &&rsp_cold, &&rsp_cold, &&rsp_cold,
        &&rsp_cold, &&rsp_cold, &&rsp_cold, &&rsp_op_053, &&rsp_cold, &&rsp_cold, &&rsp_cold, &&rsp_cold,
        &&rsp_cold, &&rsp_cold, &&rsp_op_062, &&rsp_cold, &&rsp_cold, &&rsp_cold, &&rsp_cold, &&rsp_cold,
        &&rsp_cold, &&rsp_cold, &&rsp_op_072, &&rsp_cold, &&rsp_cold, &&rsp_cold, &&rsp_cold, &&rsp_cold,
    };
#endif
#endif

#if defined(EMULATE_STATIC_PC)
    /* A branch takes its link and relative target from its own address. In
     * a delay slot PC already holds the preceding branch's target, so a
     * branch there links to slot + 8 and counts from the slot, as both RSPs
     * did under the time slice and as ares models the two PCs. No console
     * result is known for a branch in a delay slot: not hardware-verified. */
#define RSP_OPERAND_PC (fetched_pc + 4)
#else
#define RSP_OPERAND_PC PC
#endif
    halted_by_mtc0 = 0;
    PC = FIT_IMEM(GET_RCP_REG(SP_PC_REG));
#ifdef EMULATE_STATIC_PC
    if (cxd4_budgeted && cxd4_delay_pending) {
        cxd4_delay_pending = 0;
        goto set_branch_delay;
    }
#endif
    for (;;) {
#ifdef CXD4_PREDECODE
rsp_next_instruction:
#endif
        RSP_CHARGE(0, goto RSP_halted_CPU_exit_point);
#if defined(CXD4_PREDECODE) || defined(EMULATE_STATIC_PC)
        fetched_pc = FIT_IMEM(PC);
#endif
        inst_word = *(pi32)(IMEM + FIT_IMEM(PC));
#ifdef EMULATE_STATIC_PC
        PC = (PC + 0x004);
EX:
#endif
#ifdef SP_EXECUTE_LOG
        step_SP_commands(inst_word);
#endif

#if (0 != 0)
        if (GET_RCP_REG(SP_STATUS_REG) & SP_STATUS_HALT)
            goto RSP_halted_CPU_exit_point; /* Only BREAK and COP0 set this. */
        SR[zero] = 0x00000000; /* already handled on per-instruction basis */
#endif
#ifdef CXD4_PREDECODE
        decoded = &cache[fetched_pc >> 2];
        if (decoded->word != inst_word || decoded->handler == NULL) {
            decoded->word = inst_word;
            decoded->handler = dispatch[inst_word >> 26];
#ifdef CXD4_THREADED_DISPATCH
            decoded->fast = hot_dispatch[inst_word >> 26];
#endif
            if ((inst_word >> 25) == 0x25) {
                decoded->handler = vector_dispatch[(inst_word >> 21) & 15];
#ifdef CXD4_THREADED_DISPATCH
                decoded->fast = hot_vector_dispatch[(inst_word >> 21) & 15];
#endif
                decoded->vector = COP2_C2[inst_word & 63];
                decoded->vt = (inst_word >> 16) & 31;
                decoded->vs = IW_RD(inst_word);
                decoded->vd = (inst_word >> 6) & 31;
            }
#ifndef CXD4_SLICE_LOOP
            if (fetched_pc == 0xFFC) {
                decoded->handler = &&rsp_last_word;
#ifdef CXD4_THREADED_DISPATCH
                decoded->fast = &&rsp_cold;
#endif
            }
#endif
        }
        goto *decoded->handler;
#ifndef CXD4_SLICE_LOOP
rsp_last_word:
        RSP_COUNT_WRAP();
        if ((inst_word >> 25) == 0x25)
            goto *vector_dispatch[(inst_word >> 21) & 15];
        goto *dispatch[inst_word >> 26];
#endif
#else
#if defined(EMULATE_STATIC_PC) && !defined(CXD4_SLICE_LOOP)
        if (fetched_pc == 0xFFC)
            RSP_COUNT_WRAP();
#endif
        switch (inst_word >> 26) {
#endif
        RSP_CASE(000) /* SPECIAL */
            switch (SPECIAL(inst_word, RSP_OPERAND_PC)) {
            case -1: /* BREAK */
                exit_reason = RSP_EXIT_BREAK;
                goto RSP_halted_CPU_exit_point;
            case +1: /* JR and JALR */
                JUMP;
            }
            RSP_NEXT();
        RSP_CASE(001) /* REGIMM */
            if (REGIMM(inst_word, RSP_OPERAND_PC) != 0)
                JUMP;
            RSP_NEXT();
        RSP_CASE(002)
            J(inst_word);
            JUMP;
        RSP_CASE(003)
            JAL(inst_word, RSP_OPERAND_PC);
            JUMP;
        RSP_CASE(004)
            if (BEQ(inst_word, RSP_OPERAND_PC) != 0)
                JUMP;
            RSP_NEXT();
        RSP_CASE(005)
            if (BNE(inst_word, RSP_OPERAND_PC) != 0)
                JUMP;
            RSP_NEXT();
        RSP_CASE(006)
            if (BLEZ(inst_word, RSP_OPERAND_PC) != 0)
                JUMP;
            RSP_NEXT();
        RSP_CASE(007)
            if (BGTZ(inst_word, RSP_OPERAND_PC) != 0)
                JUMP;
            RSP_NEXT();
        RSP_CASE(010) /* ADDI:  Traps don't exist on the RCP. */
        RSP_CASE(011)
            ADDIU(inst_word);
            RSP_NEXT();
        RSP_CASE(012)
            SLTI(inst_word);
            RSP_NEXT();
        RSP_CASE(013)
            SLTIU(inst_word);
            RSP_NEXT();
        RSP_CASE(014)
            ANDI(inst_word);
            RSP_NEXT();
        RSP_CASE(015)
            ORI(inst_word);
            RSP_NEXT();
        RSP_CASE(016)
            XORI(inst_word);
            RSP_NEXT();
        RSP_CASE(017)
            LUI(inst_word);
            RSP_NEXT();
        RSP_CASE(020)
            COP0(inst_word);
            if (GET_RCP_REG(SP_STATUS_REG) & SP_STATUS_HALT)
            {
                if (halted_by_mtc0)
                    exit_reason = RSP_EXIT_HALT;
                goto RSP_halted_CPU_exit_point;
            }
            RSP_NEXT();
        RSP_CASE(022)
            COP2(inst_word);
            RSP_NEXT();
        RSP_CASE(040)
            LB(inst_word);
            RSP_NEXT();
        RSP_CASE(041)
            LH(inst_word);
            RSP_NEXT();
        RSP_CASE(043)
            LW(inst_word);
            RSP_NEXT();
        RSP_CASE(047) /* LWU: the RSP has 32-bit registers; same as LW. */
            LW(inst_word);
            RSP_NEXT();
        RSP_CASE(044)
            LBU(inst_word);
            RSP_NEXT();
        RSP_CASE(045)
            LHU(inst_word);
            RSP_NEXT();
        RSP_CASE(050)
            SB(inst_word);
            RSP_NEXT();
        RSP_CASE(051)
            SH(inst_word);
            RSP_NEXT();
        RSP_CASE(053)
            SW(inst_word);
            RSP_NEXT();
        RSP_CASE(062) /* LWC2 */
            MWC2_load(inst_word);
            RSP_NEXT();
        RSP_CASE(072) /* SWC2 */
            MWC2_store(inst_word);
            RSP_NEXT();
#ifdef CXD4_PREDECODE
#define RSP_VECTOR(op) \
        rsp_vector_##op: \
            COP2_decoded(op, decoded->vt, decoded->vs, decoded->vd, decoded->vector); \
            RSP_NEXT()
        RSP_VECTOR(020);
        RSP_VECTOR(021);
        RSP_VECTOR(022);
        RSP_VECTOR(023);
        RSP_VECTOR(024);
        RSP_VECTOR(025);
        RSP_VECTOR(026);
        RSP_VECTOR(027);
        RSP_VECTOR(030);
        RSP_VECTOR(031);
        RSP_VECTOR(032);
        RSP_VECTOR(033);
        RSP_VECTOR(034);
        RSP_VECTOR(035);
        RSP_VECTOR(036);
        RSP_VECTOR(037);
#undef RSP_VECTOR
#ifdef CXD4_THREADED_DISPATCH
        rsp_cold:
            goto *decoded->handler;
#endif
        rsp_reserved:
#else
        default:
#endif
            res_S();
#ifndef CXD4_PREDECODE
        }
#endif

#ifndef EMULATE_STATIC_PC
        if (stage == 2) { /* branch phase of scheduler */
            stage = 0*stage;
            PC = FIT_IMEM(temp_PC);
            GET_RCP_REG(SP_PC_REG) = temp_PC;
        } else {
            stage = 2*stage; /* next IW in branch delay slot? */
            PC = FIT_IMEM(PC + 0x004);
            GET_RCP_REG(SP_PC_REG) = 0x04001000 + PC;
        }
#else
        continue;
set_branch_delay:
#ifndef CXD4_SLICE_LOOP
        /* An endless task takes branches or runs through the end of IMEM
         * (RSP_COUNT_WRAP); 8 instructions from branch to branch is typical.
         * Out of budget, stop in front of the branch and execute it again
         * later, since a savestate cannot hold a pending branch at full
         * speed. In a delay slot PC is the first branch's target instead:
         * go on to the next branch outside one. Only a loop made of nothing but
         * branches in delay slots has none; it loses a branch, not the
         * frontend. */
        if ((cxd4_task_budget -= 8) < 0 &&
            (FIT_IMEM(PC) == FIT_IMEM(fetched_pc + 4) || cxd4_task_budget < -RSP_TASK_OVERDRAFT)) {
            restore_branch_operand(inst_word);
            PC = fetched_pc;
            exit_reason = RSP_EXIT_SPENT;
            goto RSP_halted_CPU_exit_point;
        }
#endif
        RSP_CHARGE(1, { cxd4_delay_pending = 1; goto RSP_halted_CPU_exit_point; });
#if defined(CXD4_PREDECODE) || defined(EMULATE_STATIC_PC)
        fetched_pc = FIT_IMEM(PC);
#endif
        inst_word = *(pi32)(IMEM + FIT_IMEM(PC));
        PC = FIT_IMEM(temp_PC);
        goto EX;
#endif
    }
RSP_halted_CPU_exit_point:
    GET_RCP_REG(SP_PC_REG) = 0x04001000 | FIT_IMEM(PC);
    return exit_reason;
}

#undef RSP_CASE
#undef RSP_NEXT
#undef RSP_COUNT_WRAP
#undef CXD4_PREDECODE

#undef CXD4_THREADED_DISPATCH
#undef RSP_OPERAND_PC
#undef RSP_HOT_LABELS
#undef RSP_DISPATCH
