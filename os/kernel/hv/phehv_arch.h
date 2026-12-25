// Copyright The Phorepoc Authors
// SPDX-License-Identifier: EPL-2.0
// phehv_arch.h -- what the virtual machine driver asks of an architecture. One back end is linked per kernel: arm64
// (the architecture repository's hyp folder), later VT-x and AMD-V (chosen at run time by HvArchCaps). A kernel without one
// has no HvArchCaps symbol (weak) and no device.
// Provenance: derived: new code (Phorepoc). not-read: KVM (GPL).
#ifndef __PHEHV_ARCH_H__
#define __PHEHV_ARCH_H__
#include <kernel/kern_priv.h>
#include "phehv.h"

// One virtual CPU. Run is called by one thread at a time, in its own context (preemptible, may block); the other
// functions only while it does not run, Kick from any thread at any time.
class DHvVcpu
	{
public:
	virtual ~DHvVcpu() {}
	// runs the guest until something is for the monitor; aExit in: the answer to the exit before (iData)
	virtual TInt Run(THvExit& aExit) = 0;
	virtual void Kick() = 0;
	virtual TInt SetReg(TUint aReg, TUint64 aValue) = 0;
	virtual TInt GetReg(TUint aReg, TUint64& aValue) = 0;
	virtual void Stats(THvStats& aStats) = 0;
	};

class DHvMachine
	{
public:
	virtual ~DHvMachine() {}			// after its vCPUs
	// guest memory: one physical page per 4 KB, pinned by the caller for the machine's life. aLin = its kernel address
	virtual TInt MapMemory(TUint64 aGpa, const TPhysAddr* aPages, TInt aNumPages, TUint aFlags) = 0;
	// before the first Run: what the monitor wrote must be visible to a guest that starts with its caches off
	virtual void SyncMemory(TLinAddr aLin, TUint aSize) = 0;
	virtual TInt NewVcpu(TInt aIndex, DHvVcpu*& aVcpu) = 0;
	virtual TInt SetIrq(TUint aLine, TBool aLevel) = 0;
	};

extern "C" {
void HvArchCaps(THvCaps& aCaps) __attribute__((weak));
// aRamBytes: the guest memory it will map (sizes the tables)
DHvMachine* HvArchNewMachine(TUint64 aRamBytes, TInt& aError) __attribute__((weak));
// the back end's own test: small guests that need no driver and no monitor program. In the caller's thread, which is in a
// critical section; KErrNone = passed, KErrNotSupported = no virtual machines here
TInt HvArchSelfTest() __attribute__((weak));
}
TInt HvInstallDevice();		// the driver (phehv_ldd.cpp): called once by the kernel's extension start
#endif
