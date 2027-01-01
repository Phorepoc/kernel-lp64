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
// The Phorepoc Authors - LP64: the page directories of the large region.
//
// Description:
//

/**
 @file
 @internalComponent
*/

#ifndef MPDALLOC_H
#define MPDALLOC_H


class PageDirectoryAllocator
	{
public:
	void Init2();
	TInt Alloc(TUint aOsAsid, TPhysAddr& aPageDirectory);
	void Free(TUint aOsAsid);
	void GlobalPdeChanged(TPde* aPde);

	/**
	Make the page directories for a part of the region KUserLargeBase..KUserLargeEnd of an address space, where they do not exist yet.
	They stay until #FreeLarge.

	@return KErrNone, or KErrNoMemory.

	@pre The lock of the address space is held.
	*/
	TInt AddLarge(TInt aOsAsid, TLinAddr aAddr, TSizeT aSize);

	/**
	Free the page directories made by #AddLarge. Nothing of the region is mapped any more.
	*/
	void FreeLarge(TInt aOsAsid);
private:
	void AssignPages(TUint aIndex, TUint aCount, TPhysAddr aPhysAddr);
private:
	TPhysAddr iKernelPageDirectory;
	DMemoryObject* iPageDirectoryMemory;
	TBitMapAllocator* iAllocator;
	};

extern PageDirectoryAllocator PageDirectories;


#endif
