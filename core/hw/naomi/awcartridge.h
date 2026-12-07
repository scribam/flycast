/*
 * awcartridge.h
 *
 *  Created on: Nov 5, 2018
 *      Author: flyinghead
 *  Plagiarized from mame (mame/src/mame/machine/awboard.h)
 *  // license:BSD-3-Clause
 *  // copyright-holders:Olivier Galibert,Andreas Naive
 *
 */
#pragma once
#include "naomi_cart.h"
#include <string>
#include <vector>

class ArchiveFile;

class AWCartridge: public Cartridge
{
public:
	AWCartridge(u32 size) : Cartridge(size) {}
#ifdef __vita__
	// ROM larger than the Vita can hold: unpacked once into a cache file on the card, then read
	// in 64 KB pages kept in a fixed amount of memory.
	AWCartridge(u32 size, bool streamed) : Cartridge() { RomSize = size; }
	~AWCartridge() override;
	bool isStreamedCart() const override { return RomPtr == nullptr; }
	void streamOpen(const Game *game);
	bool streamCacheValid() const { return streamValid; }
	void streamBlob(ArchiveFile *file, u32 romOffset, u32 len);
#endif

	void Init(LoadProgress *progress = nullptr, std::vector<u8> *digest = nullptr) override;
	u32 ReadMem(u32 address, u32 size) override;
	void WriteMem(u32 address, u32 data, u32 size) override;

	void *GetDmaPtr(u32 &size) override;
	void AdvancePtr(u32 size) override;
	bool GetBootId(RomBootID *bootId) override;

	void SetKey(u32 key) override;
	void Serialize(Serializer& ser) const override;
	void Deserialize(Deserializer& deser) override;

private:
	void device_reset();
	u16 decrypt16(u32 address);
#ifdef __vita__
	u16 romWordStreamed(u32 wordIndex);
	void streamLoadPage(u32 page);
	u16 romWord(u32 wordIndex) { return RomPtr != nullptr ? ((u16 *)RomPtr)[wordIndex] : romWordStreamed(wordIndex); }
	struct StreamBlob { u32 romOffset, len, fileOffset; };
	std::vector<StreamBlob> streamBlobs;
	std::string streamPath, streamKey;
	int streamFd = -1;
	bool streamValid = false;
	std::vector<u16 *> streamPageMap;
	std::vector<u32> streamSlotOwner;
	u8 *streamSlots = nullptr;
	u32 streamNextSlot = 0;
#else
	u16 romWord(u32 wordIndex) { return ((u16 *)RomPtr)[wordIndex]; }
#endif
	void recalc_dma_offset(int mode);

	u32 rombd_key;
	u32 mpr_offset, mpr_bank;
	u32 epr_offset, mpr_file_offset;
	u16 mpr_record_index, mpr_first_file_index;
	u16 decrypted_buf[16];

	u32 dma_offset, dma_limit;
};
