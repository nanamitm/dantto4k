#include "ecm.h"

namespace MmtTlv {

bool Ecm::unpack(Common::ReadStream& stream) {
    try {
        if (!MmtTableBase::unpack(stream)) {
            return false;
        }

        uint16_t uint16 = stream.getBe16U();
        sectionSyntaxIndicator = (uint16 & 0b1000000000000000) >> 15;
        sectionLength = uint16 & 0b0000111111111111;

        tlvStreamId = stream.getBe16U();

        uint8_t uint8 = stream.get8U();
        currentNextIndicator = uint8 & 1;
        sectionNumber = stream.get8U();
        lastSectionNumber = stream.get8U();

        if (sectionLength < 9 || static_cast<size_t>(sectionLength - 5) > stream.leftBytes()) {
            return false;
        }

        const size_t dataLen = static_cast<size_t>(sectionLength) - 9;
        ecmData.resize(dataLen);
        if (dataLen > 0) {
            stream.read(ecmData.data(), dataLen);
        }

        crc32 = stream.getBe32U();
    }
    catch (const std::out_of_range&) {
        return false;
    }

    return true;
}

}