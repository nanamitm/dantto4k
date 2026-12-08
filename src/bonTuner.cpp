#include "bonTuner.h"
#include <iostream>
#include <mutex>
#include "config.h"
#include "bonDriverContext.h"
#include "mmtsRecorder.h"

bool CBonTuner::init() {
	Release();

	HINSTANCE dll = LoadLibraryA(config.bondriverPath.c_str());
	if (!dll) {
		std::cerr << "Failed to load BonDriver: " << std::showbase << std::hex << GetLastError() << std::endl;
		return false;
	}

	IBonDriver2* (*CreateBonDriver)();
	CreateBonDriver = (IBonDriver2 * (*)())GetProcAddress(dll, "CreateBonDriver");

	if (!CreateBonDriver) {
		FreeLibrary(dll);

		std::cerr << "Failed to get address CreateBonDriver()" << std::endl;
		return false;
	}

	IBonDriver2* driver = CreateBonDriver();
	if (!driver) {
		FreeLibrary(dll);

		std::cerr << "Failed to get IBonDriver" << std::endl;
		return false;
	}

	std::lock_guard<std::mutex> lock(mutex);
	hBonDriverDLL = static_cast<void*>(dll);
	pBonDriver2 = driver;
	return true;
}

const bool CBonTuner::OpenTuner(void) {
	if (!pBonDriver2) return false;
	return pBonDriver2->OpenTuner();
}

void CBonTuner::CloseTuner(void) {
	if (!pBonDriver2) return;
	pBonDriver2->CloseTuner();
}

const bool CBonTuner::SetChannel(const uint8_t bCh) {
	return false;
}

const float CBonTuner::GetSignalLevel(void) {
	if (!pBonDriver2) return 0.0f;
	return pBonDriver2->GetSignalLevel();
}

const uint32_t CBonTuner::WaitTsStream(const uint32_t dwTimeOut) {
	if (!pBonDriver2) return 0;
	return pBonDriver2->WaitTsStream(dwTimeOut);
}

const uint32_t CBonTuner::GetReadyCount(void) {
	if (!pBonDriver2) return 0;
	std::lock_guard<std::mutex> lock(mutex);
	return pBonDriver2->GetReadyCount();
}

const bool CBonTuner::GetTsStream(uint8_t* pDst, uint32_t* pdwSize, uint32_t* pdwRemain) {
	if (!pDst || !pdwSize || !pdwRemain) {
		return false;
	}
	std::lock_guard<std::mutex> lock(mutex);
	uint8_t* pSrc = nullptr;
	bool ret = getTsStreamLocked(&pSrc, pdwSize, pdwRemain);
	if (ret && pSrc && *pdwSize) {
		memcpy(pDst, pSrc, *pdwSize);
	}

	return ret;
}

const bool CBonTuner::GetTsStream(uint8_t** ppDst, uint32_t* pdwSize, uint32_t* pdwRemain) {
	if (!ppDst || !pdwSize || !pdwRemain) {
		return false;
	}
	std::lock_guard<std::mutex> lock(mutex);
	return getTsStreamLocked(ppDst, pdwSize, pdwRemain);
}

const bool CBonTuner::getTsStreamLocked(uint8_t** ppDst, uint32_t* pdwSize, uint32_t* pdwRemain) {
	*ppDst = nullptr;
	*pdwSize = 0;
	*pdwRemain = 0;
	if (!pBonDriver2) return false;

	if (isPassthrough()) {
		return pBonDriver2->GetTsStream(ppDst, pdwSize, pdwRemain);
	}

	constexpr size_t kMaxPullBytes = 32 * 1024 * 1024;
	constexpr size_t kMaxPullIterations = 1024;
	size_t pulledBytes = 0;
	bool ret;
	for (size_t iter = 0; iter < kMaxPullIterations; ++iter) {
		uint8_t* source = nullptr;
		uint32_t sourceSize = 0;
		uint32_t sourceRemain = 0;
		ret = pBonDriver2->GetTsStream(&source, &sourceSize, &sourceRemain);
		if (ret && source != nullptr && sourceSize != 0) {
			if (g_bonDriverContext.mmtsDumpFs && !config.decodeDump) {
				g_bonDriverContext.mmtsDumpFs->write((char*)source, sourceSize);
			}
			inputBuffer.insert(inputBuffer.end(), source, source + sourceSize);
			pulledBytes += sourceSize;
		}
		if (!ret || sourceRemain == 0 || source == nullptr || sourceSize == 0 || pulledBytes >= kMaxPullBytes) {
			break;
		}
	}

	MmtTlv::Common::ReadStream input(inputBuffer);
	while (!input.isEof()) {
		MmtTlv::DemuxStatus status = g_bonDriverContext.demuxer.demux(input);

		if (status == MmtTlv::DemuxStatus::NotEnoughBuffer) {
			break;
		}
	}

	inputBuffer.erase(inputBuffer.begin(), inputBuffer.begin() + (inputBuffer.size() - input.leftBytes()));

	// pdwRemain tells the caller (e.g. TVTest's BonDriverSourceFilter) whether to poll
	// again immediately instead of waiting its normal poll interval. Previously this
	// always returned 0, which capped our effective throughput at one GetTsStream()
	// call per poll interval regardless of how much undemuxed data was still queued -
	// at 8K bitrates the underlying tuner driver's ring buffer could overflow during
	// that wait, corrupting MMT/TLV data (manifesting as HEVC decode errors downstream)
	// even though TS continuity counters stayed intact (we regenerate them on remux).
	if (g_bonDriverContext.remuxOutput.empty()) {
		return false;
	}

	outputBuffer.swap(g_bonDriverContext.remuxOutput);
	g_bonDriverContext.remuxOutput.clear();

	*ppDst = outputBuffer.data();
	*pdwSize = static_cast<uint32_t>(outputBuffer.size());
	*pdwRemain = static_cast<uint32_t>(inputBuffer.size());
	return true;
}

void CBonTuner::PurgeTsStream(void) {
	std::lock_guard<std::mutex> lock(mutex);

	inputBuffer.clear();
	outputBuffer.clear();
	g_bonDriverContext.remuxOutput.clear();
	g_bonDriverContext.demuxer.clear();
	g_bonDriverContext.handler.clear();

	if (!pBonDriver2) return;
	return pBonDriver2->PurgeTsStream();
}

const char* CBonTuner::GetTunerName(void) {
	if (!pBonDriver2) return "";
	return pBonDriver2->GetTunerName();
}

const bool CBonTuner::IsTunerOpening(void) {
	if (!pBonDriver2) return false;
	return pBonDriver2->IsTunerOpening();
}

const char* CBonTuner::EnumTuningSpace(const uint32_t dwSpace) {
	if (!pBonDriver2) return nullptr;
	return pBonDriver2->EnumTuningSpace(dwSpace);
}

const char* CBonTuner::EnumChannelName(const uint32_t dwSpace, const uint32_t dwChannel) {
	if (!pBonDriver2) return nullptr;
	return pBonDriver2->EnumChannelName(dwSpace, dwChannel);
}

const bool CBonTuner::SetChannel(const uint32_t dwSpace, const uint32_t dwChannel) {
	std::lock_guard<std::mutex> lock(mutex);

	inputBuffer.clear();
	outputBuffer.clear();
	g_bonDriverContext.remuxOutput.clear();
	g_bonDriverContext.demuxer.clear();
	g_bonDriverContext.handler.clear();

	const bool passthroughSpace = config.passthroughSpaces.count(dwSpace) != 0;
	passthrough.store(passthroughSpace, std::memory_order_release);

	if (passthroughSpace) {
		if (g_bonDriverContext.mmtsDumpFs) {
			g_bonDriverContext.mmtsDumpFs->close();
			g_bonDriverContext.mmtsDumpFs.reset();
		}
	}
	else if (config.mmtsDumpPath != "") {
		if (g_bonDriverContext.mmtsDumpFs) {
            g_bonDriverContext.mmtsDumpFs->close();
            g_bonDriverContext.mmtsDumpFs.reset();
		}

		g_bonDriverContext.mmtsDumpFs = std::make_unique<std::ofstream>(config.mmtsDumpPath, std::ios::binary);
		if (!g_bonDriverContext.mmtsDumpFs->is_open()) {
			std::cerr << "Failed to open mmtsDumpPath: " << config.mmtsDumpPath << std::endl;
			g_bonDriverContext.mmtsDumpFs.reset();
		}
	}

	if (!pBonDriver2) return false;
	return pBonDriver2->SetChannel(dwSpace, dwChannel);
}

const uint32_t CBonTuner::GetCurSpace(void) {
	if (!pBonDriver2) return 0;
	return pBonDriver2->GetCurSpace();
}

const uint32_t CBonTuner::GetCurChannel(void) {
	if (!pBonDriver2) return 0;
	return pBonDriver2->GetCurChannel();
}

void CBonTuner::Release(void) {
	std::lock_guard<std::mutex> lock(mutex);
	if (pBonDriver2) {
		pBonDriver2->Release();
		pBonDriver2 = nullptr;
	}
	if (hBonDriverDLL) {
		FreeLibrary(static_cast<HINSTANCE>(hBonDriverDLL));
		hBonDriverDLL = nullptr;
	}
}
