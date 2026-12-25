// Copyright The Phorepoc Authors
// SPDX-License-Identifier: EPL-2.0
// phehv_ldd.cpp -- the virtual machine driver "PheHv", linked into the kernel: one machine per channel, over the
// architecture's back end (phehv_arch.h). Every call runs in the caller's thread; Run is where a vCPU's thread lives, so
// the scheduler, priorities, processor time and Kill work on a guest as on any thread.
//
// The guest's memory is a shared chunk that belongs to the machine: committed at creation, never paged or moved, open to
// the monitor program. What the guest may cost and who may start one is decided in the two functions below, nowhere else.
// Provenance: derived: new code (Phorepoc). not-read: KVM (GPL).
#include "phehv_arch.h"

// ---- policy

// a guest needs no more rights than its monitor has; a monitor gets real processors and pinned memory
static TBool HvMayOpen()
	{ return Kern::CurrentThreadHasCapability(ECapabilityWriteDeviceData, __PLATSEC_DIAGNOSTIC_STRING("Checked by PheHv")); }

// all guests together: at most half of the RAM that would be free without them
static TUint64 HvRamLimit(TUint64 aGuestBytes)
	{ return ((TUint64)Kern::FreeRamInBytes() + aGuestBytes) / 2; }

const TUint64 KMB = 1 << 20;
const TUint64 KMaxGuestRam = 0x7FF00000;		// a chunk's size is a TInt

static TUint64 GuestBytes;						// all machines, under the system lock

// ---- the channel = a machine

class DHvChannel : public DLogicalChannelBase
	{
public:
	~DHvChannel();
	TInt DoCreate(TInt aUnit, const TDesC8* aInfo, const TVersion& aVer);
	TInt Request(TInt aReqNo, TAny* a1, TAny* a2);
private:
	TInt Create(const THvMachineInfo& aInfo);
	TInt Build(const THvMachineInfo& aInfo);
	TInt Run(TUint aVcpu, TAny* aExit);
	TInt Reg(TAny* aArg, TBool aSet);
	DHvVcpu* Claim(TUint aVcpu, TInt& aError);
	void Release(TUint aVcpu) { __atomic_store_n(&iBusy[aVcpu], 0, __ATOMIC_SEQ_CST); }
	DHvVcpu* Vcpu(TUint aVcpu) { return __atomic_load_n(&iReady, __ATOMIC_SEQ_CST) && aVcpu < iVcpus ? iVcpu[aVcpu] : NULL; }
private:
	DMutex* iMutex;					// creation, and the first Run
	DHvMachine* iMachine;
	DHvVcpu* iVcpu[KHvMaxVcpus];
	TUint32 iBusy[KHvMaxVcpus];		// a thread runs it or looks at its registers
	TUint iVcpus;
	TUint32 iReady;					// the machine is complete: iMachine, iVcpu do not change any more
	TUint32 iStarted;				// a guest has run
	TUint32 iTried;
	DChunk* iChunk;
	TLinAddr iRam;
	TUint64 iCharged;
	};

class DHvDevice : public DLogicalDevice
	{
public:
	DHvDevice() { iVersion = TVersion(KHvVersion, 0, 0); }
	TInt Install() { return SetName(&KPheHvName); }
	void GetCaps(TDes8& aDes) const { TPckgBuf<TVersion> b(iVersion); Kern::InfoCopy(aDes, b); }
	TInt Create(DLogicalChannelBase*& aChannel) { aChannel = new DHvChannel; return aChannel ? KErrNone : KErrNoMemory; }
	};

TInt HvInstallDevice()
	{
	if (!&HvArchCaps) return KErrNotSupported;
	DHvDevice* d = new DHvDevice;
	return d ? Kern::InstallLogicalDevice(d) : KErrNoMemory;
	}

TInt DHvChannel::DoCreate(TInt, const TDesC8*, const TVersion& aVer)
	{
	if (!HvMayOpen()) return KErrPermissionDenied;
	if (aVer.iMajor != KHvVersion) return KErrNotSupported;		// (the monitor and the kernel share structures)
	_LIT(KName, "PheHv");
	return Kern::MutexCreate(iMutex, KName, KMutexOrdGeneral0);
	}

DHvChannel::~DHvChannel()
	{
	// no thread is inside a call: each holds a reference on the channel
	for (TInt i = 0; i < KHvMaxVcpus; ++i) delete iVcpu[i];
	delete iMachine;				// drops the translations, then the memory may go
	if (iChunk) Kern::ChunkClose(iChunk);
	NKern::LockSystem();
	GuestBytes -= iCharged;
	NKern::UnlockSystem();
	if (iMutex) iMutex->Close(NULL);
	}

// in a critical section, iMutex held. A machine that could not be made stays unusable: close the channel
TInt DHvChannel::Build(const THvMachineInfo& aInfo)
	{
	if (iTried) return KErrAlreadyExists;
	if (!&HvArchNewMachine) return KErrNotSupported;
	THvCaps caps;
	HvArchCaps(caps);
	if (caps.iArch == EHvArchNone) return caps.iWhy;
	const TUint64 size = aInfo.iRamSize, top = (TUint64)1 << caps.iPhysBits;
	if (!size || (size & (KMB - 1)) || (aInfo.iRamBase & (2 * KMB - 1)) || size > KMaxGuestRam
		|| aInfo.iRamBase >= top || size > top - aInfo.iRamBase
		|| !aInfo.iVcpus || aInfo.iVcpus > caps.iMaxVcpus || aInfo.iVcpus > (TUint)KHvMaxVcpus)
		return KErrArgument;
	iTried = 1;
	NKern::LockSystem();
	const TUint64 limit = HvRamLimit(GuestBytes);
	const TBool ok = GuestBytes + size <= limit;
	if (ok) { GuestBytes += size; iCharged = size; }
	NKern::UnlockSystem();
	if (!ok)
		{
		Kern::Printf("[hv] %d MB refused: guests may have %d MB together", (TInt)(size >> 20), (TInt)(limit >> 20));
		return KErrNoMemory;
		}
	TChunkCreateInfo c;
	c.iType = TChunkCreateInfo::ESharedKernelMultiple;
	c.iMaxSize = (TInt)size;
	c.iMapAttr = EMapAttrCachedMax;
	c.iOwnsMemory = ETrue;
	TUint32 attr;
	TInt r = Kern::ChunkCreate(c, iChunk, iRam, attr);
	if (r == KErrNone) r = Kern::ChunkCommit(iChunk, 0, (TInt)size);
	if (r != KErrNone) return r;
	iMachine = HvArchNewMachine(size, r);
	if (!iMachine) return r;
	// the pages, 2 MB of addresses at a time
	const TInt KStep = (TInt)(2 * KMB), KPages = KStep >> 12;
	TPhysAddr* pages = (TPhysAddr*)Kern::Alloc(KPages * sizeof(TPhysAddr));
	if (!pages) return KErrNoMemory;
	for (TInt off = 0; off < (TInt)size && r >= 0; off += KStep)
		{
		const TInt n = Min(KStep, (TInt)size - off);
		TLinAddr lin; TPhysAddr pa;
		r = Kern::ChunkPhysicalAddress(iChunk, off, n, lin, attr, pa, pages);		// 1 = not contiguous
		if (r >= 0) r = iMachine->MapMemory(aInfo.iRamBase + off, pages, n >> 12, 0);
		}
	Kern::Free(pages);
	for (TUint i = 0; i < aInfo.iVcpus && r == KErrNone; ++i) r = iMachine->NewVcpu(i, iVcpu[i]);
	if (r != KErrNone) return r;
	iVcpus = aInfo.iVcpus;
	__atomic_store_n(&iReady, 1, __ATOMIC_SEQ_CST);
	return KErrNone;
	}

TInt DHvChannel::Create(const THvMachineInfo& aInfo)
	{
	NKern::ThreadEnterCS();
	Kern::MutexWait(*iMutex);
	TInt r = Build(aInfo);
	Kern::MutexSignal(*iMutex);
	if (r == KErrNone) r = Kern::MakeHandleAndOpen(NULL, iChunk);
	NKern::ThreadLeaveCS();
	return r;
	}

// the vCPU for this thread alone
DHvVcpu* DHvChannel::Claim(TUint aVcpu, TInt& aError)
	{
	DHvVcpu* v = Vcpu(aVcpu);
	aError = v ? KErrNone : KErrArgument;
	if (v && __atomic_exchange_n(&iBusy[aVcpu], 1, __ATOMIC_SEQ_CST)) { aError = KErrInUse; v = NULL; }
	return v;
	}

TInt DHvChannel::Run(TUint aVcpu, TAny* aExit)
	{
	THvExit e;
	kumemget(&e, aExit, sizeof(e));
	TInt r;
	DHvVcpu* v = Claim(aVcpu, r);
	if (!v) return r;
	if (!__atomic_load_n(&iStarted, __ATOMIC_SEQ_CST))
		{	// what the monitor loaded, for a guest that starts with its caches off
		NKern::ThreadEnterCS();
		Kern::MutexWait(*iMutex);
		if (!iStarted) iMachine->SyncMemory(iRam, (TUint)iCharged);
		__atomic_store_n(&iStarted, 1, __ATOMIC_SEQ_CST);
		Kern::MutexSignal(*iMutex);
		NKern::ThreadLeaveCS();
		}
	r = v->Run(e);						// (a killed thread leaves here for good and the vCPU stays busy: its process ends)
	Release(aVcpu);
	kumemput(aExit, &e, sizeof(e));
	return r;
	}

TInt DHvChannel::Reg(TAny* aArg, TBool aSet)
	{
	THvRegArg a;
	kumemget(&a, aArg, sizeof(a));
	TInt r;
	DHvVcpu* v = Claim(a.iVcpu, r);
	if (!v) return r;
	r = aSet ? v->SetReg(a.iReg, a.iValue) : v->GetReg(a.iReg, a.iValue);
	Release(a.iVcpu);
	if (!aSet && r == KErrNone) kumemput(aArg, &a, sizeof(a));
	return r;
	}

TInt DHvChannel::Request(TInt aReqNo, TAny* a1, TAny* a2)
	{
	const TUint n = (TUint)(TLinAddr)a1;
	switch (aReqNo)
		{
		case EHvCtlCaps:
			{
			THvCaps c;
			NKern::ThreadEnterCS();
			HvArchCaps(c);
			NKern::ThreadLeaveCS();
			kumemput(a1, &c, sizeof(c));
			return KErrNone;
			}
		case EHvCtlCreate:
			{
			THvMachineInfo i;
			kumemget(&i, a1, sizeof(i));
			return Create(i);
			}
		case EHvCtlRun: return Run(n, a2);
		case EHvCtlKick:
			{
			DHvVcpu* v = Vcpu(n);
			if (!v) return KErrArgument;
			NKern::ThreadEnterCS();
			v->Kick();
			NKern::ThreadLeaveCS();
			return KErrNone;
			}
		case EHvCtlSetReg: return Reg(a1, ETrue);
		case EHvCtlGetReg: return Reg(a1, EFalse);
		case EHvCtlSetIrq:
			{
			if (!Vcpu(0)) return KErrNotReady;
			NKern::ThreadEnterCS();				// between the line and the wake-up of its vCPU
			const TInt r = iMachine->SetIrq(n, a2 != NULL);
			NKern::ThreadLeaveCS();
			return r;
			}
		case EHvCtlStats:
			{
			DHvVcpu* v = Vcpu(n);
			if (!v) return KErrArgument;
			THvStats s;
			v->Stats(s);
			kumemput(a2, &s, sizeof(s));
			return KErrNone;
			}
		case EHvCtlSelfTest:
			{
			if (!&HvArchSelfTest) return KErrNotSupported;
			NKern::ThreadEnterCS();
			const TInt r = HvArchSelfTest();
			NKern::ThreadLeaveCS();
			return r;
			}
		default: return KErrNotSupported;
		}
	}
