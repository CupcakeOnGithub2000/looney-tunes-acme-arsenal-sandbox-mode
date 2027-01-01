#include "ppc_recomp_shared.h"

PPCFuncMapping PPCFuncMappings[] = {
	{ 0x82100000, sub_82100000 },
	{ 0x82100100, _xstart },
	{ 0x82100200, __restgprlr_14 },
	{ 0x82100300, __imp__NtCreateFile },
	{ 0x82100400, __imp__NtReadFile },
	{ 0x82100500, __imp__XamShowSigninUI },
	{ 0x82100600, __imp__KeBugCheck },
	{ 0x82100700, __imp__RtlEnterCriticalSection },
	{ 0x82100800, __imp__XamInputGetState },
	{ 0, nullptr }
};
