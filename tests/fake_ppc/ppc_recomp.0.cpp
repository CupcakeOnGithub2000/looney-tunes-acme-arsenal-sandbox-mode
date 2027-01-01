#include "ppc_recomp_shared.h"

extern void SandboxStageHook(PPCRegister& r3);
extern void SandboxCharacterHook(PPCRegister& r4, PPCRegister& r5);
extern bool SandboxWeaponUnlockedHook(PPCRegister& r3);
extern void TraceArgsHook(PPCRegister& r3, PPCRegister& r4, PPCRegister& r5, PPCRegister& r6);

__attribute__((alias("__imp___xstart"))) PPC_WEAK_FUNC(_xstart);
PPC_FUNC_IMPL(__imp___xstart) {
	PPC_FUNC_PROLOGUE();
	SandboxStageHook(ctx.r3);
	SandboxCharacterHook(ctx.r4, ctx.r5);
	if (SandboxWeaponUnlockedHook(ctx.r3)) return;
	TraceArgsHook(ctx.r3, ctx.r4, ctx.r5, ctx.r6);
	__imp__XamShowSigninUI(ctx, base);
	__imp__NtReadFile(ctx, base);
	sub_82100000(ctx, base);
	PPC_CALL_INDIRECT_FUNC(ctx.ctr.u32);
}

__attribute__((alias("__imp__sub_82100000"))) PPC_WEAK_FUNC(sub_82100000);
PPC_FUNC_IMPL(__imp__sub_82100000) {
	PPC_FUNC_PROLOGUE();
	ctx.r3.u64 = 0;
}

__attribute__((alias("__imp____restgprlr_14"))) PPC_WEAK_FUNC(__restgprlr_14);
PPC_FUNC_IMPL(__imp____restgprlr_14) {
	PPC_FUNC_PROLOGUE();
}
