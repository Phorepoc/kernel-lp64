// Copyright The Phorepoc Authors
// SPDX-License-Identifier: EPL-2.0
// phehv_ldd.cpp -- the virtual machine driver phehv.ldd, "PheHv": one machine per channel, over the architecture's physical
// driver (phehv_arch.h). Both are ordinary driver files that a monitor program loads and frees; the kernel knows nothing of
// them. Every call runs in the caller's thread; Run is where a vCPU's thread lives, so the scheduler, priorities, processor
// time and Kill work on a guest as on any thread.
//
// The guest's memory is a chunk of the monitor program. The driver pins it: it is not paged or moved, and its pages stay the
// machine's even when the monitor gives them back or ends. The kernel does not map it: a guest costs RAM, not the kernel's
// addresses. What the guest may cost and who may start one is decided in the two functions below, nowhere else.
// Provenance: derived: new code (Phorepoc). not-read: KVM (GPL).
#include "phehv_arch.h"

// ---- policy

// a guest needs no more rights than its monitor has; a monitor gets real processors and pinned memory
static TBool HvMayOpen()
	{ return Kern::CurrentThreadHasCapability(ECapabilityWriteDeviceData, __PLATSEC_DIAGNOSTIC_STRING("Checked by PheHv")); }

// what stays free for the system and its programs when all guests have their memory: a quarter of the machine's RAM, 768 MB at
// most. A guest's memory cannot be swapped out here, so a machine that does not fit is refused, not started and slow
static TUint HvKeepMb()
	{ return Min((TUint)(Kern::SuperPage().iTotalRamSize >> 20) / 4, 768u); }

// the free RAM (Kern::FreeRamInBytes ends at 2 GB: a TInt)
extern "C" TUint64 Lp64FreeRamInBytes();
static TUint HvFreeMb()
	{ return (TUint)(Lp64FreeRamInBytes() >> 20); }

const TUint64 KMB = 1 << 20;
const TUint64 KMaxGuestRam = 0x7FF00000;		// a chunk's size is a TInt
const TInt KPinStep = 16 << 20;					// one pin object each
const TInt KMaxPins = 128;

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
	DHvArch* Arch() { return (DHvArch*)iPdd; }
private:
	DMutex* iMutex;					// creation, and the first Run
	DHvMachine* iMachine;
	DHvVcpu* iVcpu[KHvMaxVcpus];
	TUint32 iBusy[KHvMaxVcpus];		// a thread runs it or looks at its registers
	TUint iVcpus;
	TUint32 iReady;					// the machine is complete: iMachine, iVcpu do not change any more
	TUint32 iStarted;				// a guest has run
	TUint32 iTried;
	TPhysicalPinObject* iPins[KMaxPins];
	TLinAddr iRam;					// in the monitor's process
	TUint iRamSize;
	};

class DHvDevice : public DLogicalDevice
	{
public:
	DHvDevice() { iVersion = TVersion(KHvVersion, 0, 0); iParseMask = KDeviceAllowPhysicalDevice; }
	TInt Install() { return SetName(&KPheHvName); }
	void GetCaps(TDes8& aDes) const { TPckgBuf<TVersion> b(iVersion); Kern::InfoCopy(aDes, b); }
	TInt Create(DLogicalChannelBase*& aChannel) { aChannel = new DHvChannel; return aChannel ? KErrNone : KErrNoMemory; }
	};

DECLARE_STANDARD_LDD() { return new DHvDevice; }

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
	for (TInt i = 0; i < KMaxPins; ++i) if (iPins[i]) Kern::DestroyPhysicalPinObject(iPins[i]);
	if (iMutex) iMutex->Close(NULL);
	}

// in a critical section, iMutex held. A machine that could not be made stays unusable: close the channel
TInt DHvChannel::Build(const THvMachineInfo& aInfo)
	{
	if (iTried) return KErrAlreadyExists;
	THvCaps caps;
	Arch()->Caps(caps);
	const TUint64 size = aInfo.iRamSize, top = (TUint64)1 << caps.iPhysBits;
	if (!size || (size & (KMB - 1)) || (aInfo.iRamBase & (2 * KMB - 1)) || size > KMaxGuestRam
		|| aInfo.iRamBase >= top || size > top - aInfo.iRamBase
		|| !aInfo.iVcpus || aInfo.iVcpus > caps.iMaxVcpus || aInfo.iVcpus > (TUint)KHvMaxVcpus)
		return KErrArgument;
	iTried = 1;
	const TUint left = HvFreeMb();						// the monitor has the memory already
	if (left < HvKeepMb())
		{
		Kern::Printf("[hv] %d MB refused: %d MB would be left, the system keeps %d", (TInt)(size >> 20), left, HvKeepMb());
		return KErrNoMemory;
		}
	iRam = (TLinAddr)aInfo.iRamHost;
	iRamSize = (TUint)size;
	TInt r;
	iMachine = Arch()->NewMachine(size, r);
	if (!iMachine) return r;
	TPhysAddr* pages = (TPhysAddr*)Kern::Alloc((KPinStep >> 12) * sizeof(TPhysAddr));
	if (!pages) return KErrNoMemory;
	for (TInt off = 0, i = 0; off < (TInt)size && r == KErrNone; off += KPinStep, ++i)
		{
		const TInt n = Min(KPinStep, (TInt)size - off);
		TPhysAddr pa; TUint32 attr; TUint colour;
		r = Kern::CreatePhysicalPinObject(iPins[i]);
		if (r == KErrNone) r = Kern::PinPhysicalMemory(iPins[i], iRam + off, n, EFalse, pa, pages, attr, colour);
		if (r == KErrNone) r = iMachine->MapMemory(aInfo.iRamBase + off, pages, n >> 12, 0);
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
	// the memory must be the caller's own and writable: read and written back the way a user access does it, so any other address
	// ends the thread like every bad pointer. Both ends of each part: a part is pinned only when it lies in one mapping
	if (aInfo.iRamSize > KMaxGuestRam || (aInfo.iRamHost & (KMB / 256 - 1))) return KErrArgument;
	for (TUint64 off = 0; off < aInfo.iRamSize; off += KPinStep)
		{
		const TUint64 last = Min<TUint64>(off + KPinStep, aInfo.iRamSize) - 1;
		TUint8 b;
		kumemget(&b, (TAny*)(TLinAddr)(aInfo.iRamHost + off), 1);
		kumemput((TAny*)(TLinAddr)(aInfo.iRamHost + off), &b, 1);
		kumemget(&b, (TAny*)(TLinAddr)(aInfo.iRamHost + last), 1);
		kumemput((TAny*)(TLinAddr)(aInfo.iRamHost + last), &b, 1);
		}
	NKern::ThreadEnterCS();
	Kern::MutexWait(*iMutex);
	TInt r = Build(aInfo);
	Kern::MutexSignal(*iMutex);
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
		XTRAPD(gone, XT_DEFAULT, if (!iStarted) iMachine->SyncMemory(iRam, iRamSize));		// (gone: the monitor gave the memory back)
		(void)gone;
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
			Arch()->Caps(c);
			NKern::ThreadLeaveCS();
			const TUint room = HvFreeMb(), keep = HvKeepMb();
			c.iRoomMb = room > keep ? Min(room - keep, (TUint)(KMaxGuestRam >> 20)) : 0;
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
		default: return KErrNotSupported;
		}
	}
