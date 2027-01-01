#if defined(__SYMBIAN_LP64__)
#define LP64_PD_CLAIM ((KPageDirectoryEnd-KPageDirectoryBase)|1)
#else
#define LP64_PD_CLAIM KPageDirectorySize
#endif
// Copyright (c) 2007-2009 Nokia Corporation and/or its subsidiary(-ies).
// All rights reserved.
// This component and the accompanying materials are made available
// under the terms of the License "Eclipse Public License v1.0"
// which accompanies this distribution, and is available
// at the URL "http://www.eclipse.org/legal/epl-v10.html".
//
// Initial Contributors:
// Nokia Corporation - initial contribution.
//
// Contributors:
//
// Description:
//

#include "memmodel.h"
#include "mm.h"
#include "mmu.h"

#include "mpdalloc.h"
#include "mobject.h"
#include "cache_maintenance.inl"
#include "mptalloc.h"


// check enough space for page directories...
__ASSERT_COMPILE(KNumOsAsids <= (KPageDirectoryEnd-KPageDirectoryBase)/KPageDirectorySize);


PageDirectoryAllocator PageDirectories;


const TUint KLocalPdShift = KPageDirectoryShift > KPageShift ? KPageDirectoryShift-1 : KPageShift;
const TUint KLocalPdSize = 1<<KLocalPdShift;
const TUint KLocalPdPages = 1<<(KLocalPdShift-KPageShift);


__ASSERT_COMPILE((KPageDirectoryBase&(31*KPageDirectorySize))==0); // following code assumes this alignment

void PageDirectoryAllocator::GlobalPdeChanged(TPde* aPde)
	{
	__NK_ASSERT_DEBUG(MmuLock::IsHeld());
	__NK_ASSERT_DEBUG(TLinAddr(aPde)>=KPageDirectoryBase);
	__NK_ASSERT_DEBUG(TLinAddr(aPde)<KPageDirectoryEnd);
	__NK_ASSERT_DEBUG(KLocalPdSize==(TUint)KPageDirectorySize); // shouldn't be called if we have separate global PDs

#if defined(__SYMBIAN_LP64__)
	TLinAddr addr = (TLinAddr(aPde)&KPageDirectoryMask)*(KChunkSize/sizeof(TPde))+KUserWindowBase;
#else
	TLinAddr addr = (TLinAddr(aPde)&KPageDirectoryMask)*(KChunkSize/sizeof(TPde));
#endif
	if(addr<KGlobalMemoryBase)
		return; // change was in local part of PD, so nothing to do
	if(addr-KIPCAlias<KIPCAliasAreaSize)
		return; // change was in IPC alias area, so nothing to do
	if(!iAllocator)
		return; // not yet initialised

	TRACE2(("PageDirectoryAllocator::GlobalPdeChanged(0x%08x)",aPde));
	TPde pde = *aPde;
	TLinAddr pPde = KPageDirectoryBase+(TLinAddr(aPde)&KPageDirectoryMask); // first page directory

	// copy PDE to all allocated page directories
	pPde -= KPageDirectorySize; // start off at PD minus one
	TLinAddr lastPd = KPageDirectoryBase+(KNumOsAsids-1)*KPageDirectorySize;
	TUint32* ptr = iAllocator->iMap;
	do
		{
		TUint32 bits = ~*ptr++;
		do
			{
			pPde += KPageDirectorySize; // step to next page directory
			if(bits&0x80000000u)
				{
				TRACE2(("!PDE %x=%x",pPde,pde));
				*(TPde*)pPde = pde;
				CacheMaintenance::SinglePdeUpdated(pPde);
				}
			}
		while(bits<<=1);
		pPde |= 31*KPageDirectorySize; // step to next group of 32 PDs
		}
	while(pPde<lastPd);
	}


void PageDirectoryAllocator::Init2()
	{
	TRACEB(("PageDirectoryAllocator::Init2()"));

	// construct memory object for page directories...
#if defined(__CPU_PAGE_TABLES_FULLY_CACHED)
	TMemoryAttributes memAttr = EMemoryAttributeStandard;
#else
	TMemoryAttributes memAttr = (TMemoryAttributes)(EMemoryAttributeNormalUncached|EMemoryAttributeDefaultShareable);
#endif
	TInt r = MM::InitFixedKernelMemory(iPageDirectoryMemory, KPageDirectoryBase, KPageDirectoryEnd, LP64_PD_CLAIM, EMemoryObjectHardware, EMemoryCreateNoWipe, memAttr, EMappingCreateFixedVirtual);
	__NK_ASSERT_ALWAYS(r==KErrNone);

	// initialise kernel page directory...
	TPhysAddr kernelPd = Mmu::LinearToPhysical((TLinAddr)Mmu::PageDirectory(KKernelOsAsid));
	iKernelPageDirectory = kernelPd;
	((DMemModelProcess*)K::TheKernelProcess)->iPageDir = kernelPd;
#if defined(__SYMBIAN_LP64__)
	AssignPages(KKernelOsAsid*(KPageDirectorySize>>KPageShift),KPageDirectorySize>>KPageShift,kernelPd);
	AssignPages(KNumOsAsids*(KPageDirectorySize>>KPageShift),KPageDirectorySize>>KPageShift,Mmu::LinearToPhysical((TLinAddr)Mmu::PageDirectory(KNumOsAsids)));
#else
	AssignPages(KKernelOsAsid*(KPageDirectorySize>>KPageShift),KPageDirectorySize>>KPageShift,kernelPd);
#endif

	// construct allocator...
	iAllocator = TBitMapAllocator::New(KNumOsAsids,ETrue);
	__NK_ASSERT_ALWAYS(iAllocator);
	iAllocator->Alloc(KKernelOsAsid,1); // kernel page directory already allocated

	TRACEB(("PageDirectoryAllocator::Init2 done"));
	}


void PageDirectoryAllocator::AssignPages(TUint aIndex, TUint aCount, TPhysAddr aPhysAddr)
	{
	__NK_ASSERT_DEBUG(aCount<=KMaxPageInfoUpdatesInOneGo);
	MmuLock::Lock();
	SPageInfo* pi = SPageInfo::FromPhysAddr(aPhysAddr);
	SPageInfo* piEnd = pi+aCount;
	while(pi<piEnd)
		{
		pi->SetPhysAlloc(iPageDirectoryMemory,aIndex);
		++pi;
		++aIndex;
		}
	MmuLock::Unlock();
	}


TInt PageDirectoryAllocator::Alloc(TUint aOsAsid, TPhysAddr& aPageDirectory)
	{
	TRACE(("PageDirectoryAllocator::Alloc(%d)",aOsAsid));

	// get memory for local page directory...
	Mmu& m = TheMmu;
	TUint offset = aOsAsid*KPageDirectorySize;
	TPhysAddr pdPhys;
	RamAllocLock::Lock();
	TInt r = m.AllocContiguousRam(pdPhys, KLocalPdPages, KLocalPdShift-KPageShift, iPageDirectoryMemory->RamAllocFlags());
	if(r==KErrNone)
		{
		AssignPages(offset>>KPageShift,KLocalPdPages,pdPhys);

#ifdef BTRACE_KERNEL_MEMORY
		BTrace4(BTrace::EKernelMemory, BTrace::EKernelMemoryMiscAlloc, KLocalPdPages << KPageShift);
		Epoc::KernelMiscPages += KLocalPdPages;
#endif
		}
	RamAllocLock::Unlock();

	if(r==KErrNone)
		{
		TRACE(("PageDirectoryAllocator::Alloc pdPhys = 0x%08x",pdPhys));

		// map local page directory...
		r = MM::MemoryAddContiguous(iPageDirectoryMemory,MM::BytesToPages(offset),KLocalPdPages,pdPhys);
		if(r!=KErrNone)
			{
			RamAllocLock::Lock();
			m.FreeContiguousRam(pdPhys,KLocalPdPages);

#ifdef BTRACE_KERNEL_MEMORY
			BTrace4(BTrace::EKernelMemory, BTrace::EKernelMemoryMiscFree, KLocalPdPages << KPageShift);
			Epoc::KernelMiscPages -= KLocalPdPages;
#endif
			RamAllocLock::Unlock();
			}
		else
			{
			aPageDirectory = pdPhys;

			TPde* pd = Mmu::PageDirectory(aOsAsid);
#if defined(__SYMBIAN_LP64__)
			const TUint globalOffset = ((KGlobalMemoryBase-KUserWindowBase)>>KChunkShift)*sizeof(TPde);
#else
			const TUint globalOffset = (KGlobalMemoryBase>>KChunkShift)*sizeof(TPde); // start of global part
#endif

			// clear local entries in page directory...
			memclr(pd,globalOffset);
			CacheMaintenance::PdesInitialised((TLinAddr)pd,globalOffset);

			if(KLocalPdSize<(TUint)KPageDirectorySize)
				{
				// map global page directory after local part...
				__NK_ASSERT_DEBUG(KLocalPdSize==globalOffset);
				r = MM::MemoryAddContiguous(iPageDirectoryMemory, MM::BytesToPages(offset+KLocalPdSize), 
						(KPageDirectorySize-KLocalPdSize)/KPageSize, iKernelPageDirectory+KLocalPdSize);
				__NK_ASSERT_DEBUG(r==KErrNone); // can't fail
				MmuLock::Lock(); // need lock because allocator not otherwise atomic
				iAllocator->Alloc(aOsAsid,1);
				MmuLock::Unlock();
				}
			else
				{
				// copy global entries to local page directory...
				TPde* globalPd = Mmu::PageDirectory(KKernelOsAsid);
				MmuLock::Lock(); // need lock because allocator not otherwise atomic, also  to make sure GlobalPdeChanged() only accesses extant PDs
				memcpy((TUint8*)pd+globalOffset,(TUint8*)globalPd+globalOffset,KPageDirectorySize-globalOffset);
				iAllocator->Alloc(aOsAsid,1);
				MmuLock::Unlock();
				CacheMaintenance::PdesInitialised((TLinAddr)((TUint8*)pd+globalOffset),KPageDirectorySize-globalOffset);
				}
			}
		}
	TRACE(("PageDirectoryAllocator::Alloc returns %d",r));
	return r;
	}


void PageDirectoryAllocator::Free(TUint aOsAsid)
	{
	TRACE(("PageDirectoryAllocator::Free(%d)",aOsAsid));

	MmuLock::Lock(); // need lock because allocator not otherwise atomic, also to make sure GlobalPdeChanged() only accesses extant PDs
	iAllocator->Free(aOsAsid, 1);
	MmuLock::Unlock();

	const TUint KPageDirectoryPageCount = KPageDirectorySize>>KPageShift;
	TPhysAddr pages[KPageDirectoryPageCount];
	TUint n = MM::MemoryRemovePages(iPageDirectoryMemory,aOsAsid*KPageDirectoryPageCount,KPageDirectoryPageCount,pages);
	(void)n;
	__NK_ASSERT_DEBUG(n==KPageDirectoryPageCount);

	RamAllocLock::Lock();
	Mmu& m = TheMmu;
	// Page directories are fixed.
	m.FreeRam(pages, KLocalPdPages, EPageFixed);

#ifdef BTRACE_KERNEL_MEMORY
	BTrace4(BTrace::EKernelMemory, BTrace::EKernelMemoryMiscFree, KLocalPdPages << KPageShift);
	Epoc::KernelMiscPages -= KLocalPdPages;
#endif
	RamAllocLock::Unlock();
	}


//
// The large region of a program (KUserLargeBase..KUserLargeEnd)
//
// One page directory of 4 KB covers 1 GB, KChunkSize for each entry. It is a page from the allocator of the page tables: the same size and the
// same kind of memory, fixed in RAM and visible to the kernel. The level above belongs to the board (BoardSetLargeDirectory).
//

const TUint KLargePdShift = 30;
const TUint KLargePds = (TUint)((KUserLargeEnd-KUserLargeBase)>>KLargePdShift);
const TUint KPdesInLargePd = 1u<<(KLargePdShift-KChunkShift);

__ASSERT_COMPILE(KPdesInLargePd*sizeof(TPde)==(TUint)KPageTableSize);
__ASSERT_COMPILE(KPageTableSize==KPageSize);
__ASSERT_COMPILE(((KUserLargeBase|KUserLargeEnd)&((1u<<KLargePdShift)-1))==0);

/** The directories of each address space by their linear addresses; 0 for a program without large memory. */
static TPde** LargePds[KNumOsAsids];

/** What an address without a directory reads: no entry. Nothing is ever written here. */
static TPde NoLargePd[KPdesInLargePd] __attribute__((aligned(4096)));

/** The level above: entry aIndex (1 GB each, from KUserLargeBase) of this address space refers to the directory at aPd, or to nothing (0). */
extern void BoardSetLargeDirectory(TInt aOsAsid, TUint aIndex, TPhysAddr aPd);


TPde* Mmu::LargePageDirectoryEntry(TInt aOsAsid, TLinAddr aAddress)
	{
	const TUint pde = (TUint)(aAddress>>KChunkShift)&(KPdesInLargePd-1);
	TPde** pds = LargePds[aOsAsid];
	TPde* pd = pds ? pds[(aAddress-KUserLargeBase)>>KLargePdShift] : 0;
	return (pd ? pd : NoLargePd)+pde;
	}


TInt PageDirectoryAllocator::AddLarge(TInt aOsAsid, TLinAddr aAddr, TSizeT aSize)
	{
	TRACE(("PageDirectoryAllocator::AddLarge(%d,0x%lx,0x%lx)",aOsAsid,aAddr,aSize));
	__NK_ASSERT_DEBUG(aAddr>=KUserLargeBase && aAddr+aSize<=KUserLargeEnd && aSize);

	if(!LargePds[aOsAsid])
		{
		TPde** pds = (TPde**)Kern::AllocZ(KLargePds*sizeof(TPde*));
		if(!pds)
			return KErrNoMemory;
		__e32_memory_barrier();
		LargePds[aOsAsid] = pds;
		}

	TPde** pds = LargePds[aOsAsid];
	const TUint last = (TUint)((aAddr+aSize-1-KUserLargeBase)>>KLargePdShift);
	for(TUint i = (TUint)((aAddr-KUserLargeBase)>>KLargePdShift); i<=last; ++i)
		{
		if(pds[i])
			continue;
		::PageTables.Lock();
		TPte* pt = ::PageTables.Alloc(EFalse); // all entries clear
		TPhysAddr phys = pt ? Mmu::PageTablePhysAddr(pt) : 0;
		::PageTables.Unlock();
		if(!pt)
			return KErrNoMemory; // those made so far serve the next request
		MmuLock::Lock();
		pds[i] = (TPde*)pt;
		BoardSetLargeDirectory(aOsAsid,i,phys);
		MmuLock::Unlock();
		}
	return KErrNone;
	}


void PageDirectoryAllocator::FreeLarge(TInt aOsAsid)
	{
	TPde** pds = LargePds[aOsAsid];
	if(!pds)
		return;
	TRACE(("PageDirectoryAllocator::FreeLarge(%d)",aOsAsid));

	// no processor may still find them...
	MmuLock::Lock();
	LargePds[aOsAsid] = 0;
	for(TUint i = 0; i<KLargePds; ++i)
		if(pds[i])
			BoardSetLargeDirectory(aOsAsid,i,0);
	MmuLock::Unlock();
	InvalidateTLBForAsid(aOsAsid);

	::PageTables.Lock();
	for(TUint i = 0; i<KLargePds; ++i)
		if(pds[i])
			::PageTables.Free((TPte*)pds[i]);
	::PageTables.Unlock();
	Kern::Free(pds);
	}
