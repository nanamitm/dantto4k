#include "remuxerHandler.h"
#include <climits>
#include "accessControlDescriptor.h"
#include "contentCopyControlDescriptor.h"
#include "mhAudioComponentDescriptor.h"
#include "mhContentDescriptor.h"
#include "mhEventGroupDescriptor.h"
#include "mhExtendedEventDescriptor.h"
#include "mhLinkageDescriptor.h"
#include "mhLogoTransmissionDescriptor.h"
#include "mhParentalRatingDescriptor.h"
#include "mhSeriesDescriptor.h"
#include "mhShortEventDescriptor.h"
#include "mhSiParameterDescriptor.h"
#include "mhStreamIdentificationDescriptor.h"
#include "mhTransportProtocolDescriptor.h"
#include "mhSimpleApplicationLocationDescriptor.h"
#include "mhApplicationBoundaryAndPermissionDescriptor.h"
#include "multimediaServiceInformationDescriptor.h"
#include "networkNameDescriptor.h"
#include "serviceListDescriptor.h"
#include "videoComponentDescriptor.h"
#include "mhServiceDescriptor.h"
#include "descriptorConverter.h"
#include "mhAit.h"
#include "mhBit.h"
#include "mhCdt.h"
#include "mhEit.h"
#include "mhSdt.h"
#include "mhTot.h"
#include "mpt.h"
#include "nit.h"
#include "plt.h"
#include "pesPacket.h"
#include "adtsConverter.h"
#include "mmtTlvDemuxer.h"
#include "timebase.h"
#include "timeUtil.h"
#include "config.h"
#include "ntp.h"
#include "b24SubtitleConverter.h"
#include "ttml/drcs.h"
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <fstream>
#include <mutex>

static std::mutex g_subtitleDebugLogMutex;

void subtitleDebugLog(const std::string& line) {
    if (config.subtitleDebugLogPath.empty()) {
        return;
    }

    std::lock_guard<std::mutex> lock(g_subtitleDebugLogMutex);
    std::ofstream stream(config.subtitleDebugLogPath, std::ios::app | std::ios::binary);
    if (stream) {
        stream << line << "\n";
    }
}

namespace {

uint64_t applyPtsOffset(uint64_t raw90k, int64_t offset90k) {
    if (offset90k > 0) {
        const uint64_t uoff = static_cast<uint64_t>(offset90k);
        return raw90k > uoff ? raw90k - uoff : 0;
    }
    if (offset90k < 0) {
        const uint64_t add = (offset90k == INT64_MIN)
            ? (static_cast<uint64_t>(INT64_MAX) + 1ULL)
            : static_cast<uint64_t>(-offset90k);
        return raw90k + add;
    }
    return raw90k;
}

// Captions waiting for their DRCS glyphs are held in mapPendingSubtitleTtml.
// The glyph resource may never arrive - tuning in mid-broadcast, or a resource
// riding an asset the demuxer drops - and nothing else drains the queue before
// clear(), so bound it. A caption held past this many arrivals has missed its
// slot anyway, so the oldest one goes first.
constexpr size_t MAX_PENDING_SUBTITLE_TTML = 32;

// How far ahead of the media clock a subtitle document's own reference time is
// still believed. Beyond this the reference is treated as broken and the clock
// is used instead. Measured over 127 caption documents from a 4K capture, the
// reference timeline ran between 0.65 s and 0.00 s *behind* the clock and never
// ahead of it, so this bound is deliberately far looser than anything observed:
// it only has to separate a plausible lead from the failure it guards against,
// a zero or stale NTP reference, which is off by hours or decades.
constexpr uint64_t kMaxSubtitleLead90k = 30 * 90000;

int convertRunningStatus(int runningStatus) {
    switch (runningStatus) {
    case 0:
        return 0;
    case 1:
        return 1;
    case 2:
        return 2;
    case 3:
        return 3;
    case 4:
        return 4;
    default:
        return 0;
    }
}

// Asset types that MmtTlvDemuxer::processMmtPackageTable() assigns a stream
// index to. The PMT builder resolves each asset by packet_id, since stream
// indices are global across packages and remain stable across MPT updates.
bool isIndexedAssetType(uint32_t assetType) {
    switch (assetType) {
    case MmtTlv::AssetType::hev1:
    case MmtTlv::AssetType::mp4a:
    case MmtTlv::AssetType::stpp:
    case MmtTlv::AssetType::aapp:
        return true;
    default:
        return false;
    }
}

int assetType2streamType(uint32_t assetType) {
    int stream_type = 0;
    switch (assetType) {
    case MmtTlv::AssetType::hev1:
        stream_type = StreamType::VIDEO_HEVC;
        break;
    case MmtTlv::AssetType::mp4a:
        stream_type = config.disableADTSConversion ? StreamType::AUDIO_AAC_LATM : StreamType::AUDIO_AAC;
        break;
    case MmtTlv::AssetType::stpp:
        stream_type = StreamType::PRIVATE_DATA;
        break;
    }

    return stream_type;
}

uint8_t convertTableId(uint8_t mmtTableId) {
    switch (mmtTableId) {
    case MmtTlv::MmtTableId::Mpt:
        return 0x02;
    case MmtTlv::MmtTableId::Plt:
        return 0x00;
    case MmtTlv::MmtTableId::MhEitPf:
        return 0x4E;
    case MmtTlv::MmtTableId::MhEitS_0:
    case MmtTlv::MmtTableId::MhEitS_1:
    case MmtTlv::MmtTableId::MhEitS_2:
    case MmtTlv::MmtTableId::MhEitS_3:
    case MmtTlv::MmtTableId::MhEitS_4:
    case MmtTlv::MmtTableId::MhEitS_5:
    case MmtTlv::MmtTableId::MhEitS_6:
    case MmtTlv::MmtTableId::MhEitS_7:
    case MmtTlv::MmtTableId::MhEitS_8:
    case MmtTlv::MmtTableId::MhEitS_9:
    case MmtTlv::MmtTableId::MhEitS_10:
    case MmtTlv::MmtTableId::MhEitS_11:
    case MmtTlv::MmtTableId::MhEitS_12:
    case MmtTlv::MmtTableId::MhEitS_13:
    case MmtTlv::MmtTableId::MhEitS_14:
    case MmtTlv::MmtTableId::MhEitS_15:
        return 0x50;
    case MmtTlv::MmtTableId::MhTot:
        return 0x73;
    case MmtTlv::MmtTableId::MhBit:
        return 0xC4;
    case MmtTlv::MmtTableId::MhSdtActual:
        return 0x42;
    case MmtTlv::MmtTableId::MhCdt:
        return 0xC8;
    }

    return 0xFF;
}

} // anonymous namespace

void RemuxerHandler::onVideoData(const MmtTlv::MmtStream& mmtStream, const MmtTlv::MfuData& mfuData) {
    writeStream(mmtStream, mfuData, mfuData.data);
}

void RemuxerHandler::onAudioData(const MmtTlv::MmtStream& mmtStream, const MmtTlv::MfuData& mfuData) {
    // ADTS conversion for 22.2ch is not implemented.
    if (mmtStream.is22_2chAudio()) {
        subtitleDebugLog(
            "audio 22.2ch passthrough"
            " stream=" + std::to_string(mfuData.streamIndex) +
            " pid=" + std::to_string(mmtStream.getMpeg2PacketId()) +
            " componentTag=" + std::to_string(mmtStream.getComponentTag()) +
            " pts=" + std::to_string(mfuData.pts) +
            " dts=" + std::to_string(mfuData.dts) +
            " bytes=" + std::to_string(mfuData.data.size()));
        writeStream(mmtStream, mfuData, mfuData.data);
        return;
    }

    if (config.disableADTSConversion) {
        writeStream(mmtStream, mfuData, mfuData.data);
        return;
    }

    ADTSConverter converter;
    std::vector<uint8_t> output;
    if (!converter.convert(mfuData.data.data(), mfuData.data.size(), output)) {
        adtsDropCount++;
        return;
    }

    writeStream(mmtStream, mfuData, output);
}

void RemuxerHandler::onSubtitleData(const MmtTlv::MmtStream& mmtStream, const struct MmtTlv::MfuData& mfuData) {
    const auto& subtitleInfo = mmtStream.additionalAribSubtitleInfo();
    if (!subtitleInfo) {
        return;
    }

    // ARIB-TTML
    if (subtitleInfo->subtitleFormat != 0) {
        subtitleOtherFormatDropCount++;
        return;
    }

    const bool synchronized = mmtStream.isClosedCaption();
    if ((!synchronized && !mmtStream.isSuperimposition()) ||
        (!synchronized && subtitleInfo->tmd != 0b1111)) {
        return;
    }

    forwardCaptionToApplication(mmtStream, mfuData, *subtitleInfo);

    std::string ttml(mfuData.data.begin(), mfuData.data.end());
    const uint32_t streamIndex = mmtStream.getStreamIndex();
    subtitleDebugLog("subtitle mfu stream=" + std::to_string(streamIndex) +
        " type=" + std::to_string(mfuData.subtitleDataType) +
        " sub=" + std::to_string(mfuData.subtitleSubsampleNumber) +
        "/" + std::to_string(mfuData.subtitleLastSubsampleNumber) +
        " size=" + std::to_string(mfuData.data.size()));

    // A non-zero data type carries a subtitle resource (an SVG font) rather
    // than a TTML document. Its glyphs define the DRCS patterns that later
    // captions designate, so captions that arrive first are held back until
    // the glyphs they need are known.
    if (mfuData.subtitleDataType != 0) {
        auto glyphs = arib::ttml::parse_svg_glyph_resource(ttml);
        subtitleDebugLog("subtitle resource stream=" + std::to_string(streamIndex) +
            " glyphs=" + std::to_string(glyphs.size()));
        if (!glyphs.empty()) {
            auto& streamGlyphs = mapSubtitleDrcsGlyphs[streamIndex];
            streamGlyphs.insert(glyphs.begin(), glyphs.end());

            auto pending = std::move(mapPendingSubtitleTtml[streamIndex]);
            mapPendingSubtitleTtml.erase(streamIndex);
            for (const auto& pendingTtml : pending) {
                if (arib::ttml::has_missing_drcs_glyph(pendingTtml, streamGlyphs)) {
                    subtitleDebugLog("subtitle pending keep stream=" + std::to_string(streamIndex));
                    mapPendingSubtitleTtml[streamIndex].push_back(pendingTtml);
                }
                else {
                    subtitleDebugLog("subtitle pending flush stream=" + std::to_string(streamIndex));
                    convertAndWriteSubtitle(mmtStream, pendingTtml);
                }
            }
        }
        return;
    }

    auto& streamGlyphs = mapSubtitleDrcsGlyphs[streamIndex];
    if (arib::ttml::contains_drcs_codepoint(ttml) &&
        arib::ttml::has_missing_drcs_glyph(ttml, streamGlyphs)) {
        subtitleDebugLog("subtitle pending add stream=" + std::to_string(streamIndex));
        auto& pending = mapPendingSubtitleTtml[streamIndex];
        if (pending.size() >= MAX_PENDING_SUBTITLE_TTML) {
            subtitleDebugLog("subtitle pending overflow stream=" + std::to_string(streamIndex) +
                ", dropping oldest");
            subtitlePendingDropCount++;
            pending.erase(pending.begin());
        }
        pending.push_back(std::move(ttml));
        return;
    }

    subtitleDebugLog("subtitle convert now stream=" + std::to_string(streamIndex));
    convertAndWriteSubtitle(mmtStream, ttml);
}

void RemuxerHandler::convertAndWriteSubtitle(const MmtTlv::MmtStream& mmtStream, const std::string& ttml) {
    const auto& subtitleInfo = mmtStream.additionalAribSubtitleInfo();
    if (!subtitleInfo) {
        return;
    }

    const bool synchronized = mmtStream.isClosedCaption();
    const auto pesType = synchronized ? B24::PESData::PESType::Synchronized : B24::PESData::PESType::Asynchronous;

    std::list<B24SubtitleOutput> output;
    B24SubtitleConverter::convert(ttml, output, pesType, subtitleInfo->resolution,
        mapSubtitleDrcsGlyphs[mmtStream.getStreamIndex()], subtitleInfo->tmd == 0b1111);
    subtitleDebugLog("subtitle converted stream=" + std::to_string(mmtStream.getStreamIndex()) +
        " pes=" + std::to_string(output.size()));
    subtitleDocumentCount++;
    if (output.empty()) {
        return;
    }

    const uint64_t clockPts = lastPcr / 300;
    const auto basePts = subtitleInfo->tmd == 0b1111
        ? std::nullopt
        : subtitleBasePts(*subtitleInfo);

    if (!basePts && clockPts == 0) {
        // Neither a reference time nor a media clock: there is nothing to place
        // the document against, and guessing would put it at PTS ~0 where no
        // player will show it.
        subtitleTimelineDropCount++;
        subtitleDebugLog("subtitle no timeline anchor, dropping stream=" +
            std::to_string(mmtStream.getStreamIndex()));
        return;
    }

    // Signed until the final PTS: with a PTS offset (an editor exporting a cut
    // that starts after the program did), TTML time zero lands before PTS 0
    // while the cues themselves land after it.
    const int64_t clock = static_cast<int64_t>(clockPts);
    const auto beginPts = [](const B24SubtitleOutput& out) {
        return static_cast<int64_t>(out.begin.value_or(0)) * 90;
    };
    int64_t base = basePts.value_or(clock);
    int64_t firstPts = base + beginPts(output.front());

    // A reference time far ahead of the clock is not a caption scheduled for
    // later, it is a broken descriptor - a stale reference carried over from a
    // previous program, or one that never got a real NTP value. Placing the
    // document there means it is never shown, so fall back to the clock.
    // Captions are muxed close to the time they are displayed; the window only
    // has to be wide enough to cover that lead.
    if (clockPts != 0 && firstPts > clock + static_cast<int64_t>(kMaxSubtitleLead90k)) {
        subtitleDebugLog("subtitle reference time implausible, using clock"
            " base=" + std::to_string(base) +
            " first=" + std::to_string(firstPts) +
            " clock=" + std::to_string(clockPts));
        base = clock;
        firstPts = base + beginPts(output.front());
    }

    // One shift for the whole document. Anchoring each cue on the clock
    // independently re-spaces them by mux timing, which collapses a page of
    // cues onto a single timestamp and makes fixed-duration captions overlap.
    // Outputs arrive in ascending time order (build_render_actions() walks a
    // time-ordered map), so the first one carries the earliest offset.
    const int64_t shift = firstPts < clock ? clock - firstPts : 0;

    subtitleDebugLog("subtitle timeline stream=" + std::to_string(mmtStream.getStreamIndex()) +
        " base=" + std::to_string(base) +
        " first=" + std::to_string(firstPts) +
        " clock=" + std::to_string(clockPts) +
        " lead=" + std::to_string(firstPts - clock) +
        " shift=" + std::to_string(shift));

    for (const auto& pesData : output) {
        // An output with no begin time carries no timing of its own: either the
        // leading cue had no begin attribute, or the document had no cues at all
        // and this is the clear-screen statement. Both belong at the document
        // base. A clear additionally must not be scheduled ahead of the clock,
        // or what is on screen stays there until the clock catches up.
        const int64_t signedPts = base + beginPts(pesData) + shift;
        uint64_t pts = signedPts > 0 ? static_cast<uint64_t>(signedPts) : 0;
        if (pesData.clear && clockPts != 0 && pts > clockPts) {
            pts = clockPts;
        }
        writeSubtitle(mmtStream, pesData, pts);
        subtitlePesCount++;
    }
}

// Data broadcasting applications read captions themselves (addCaptionListener),
// and receivers can show them without the B24 conversion, so the ARIB-TTML
// documents and their resources go to the app data PID as they are. A document carries the PTS its time zero maps to, chosen like the B24
// conversion does; resources are used as soon as they arrive.
void RemuxerHandler::forwardCaptionToApplication(const MmtTlv::MmtStream& mmtStream, const MmtTlv::MfuData& mfuData,
    const MmtTlv::AdditionalAribSubtitleInfo& subtitleInfo) {
    if (!config.appDataTransport) {
        return;
    }
    // A TMD of 1111 has no time control: the document is presented on arrival.
    std::optional<uint64_t> pts;
    if (mfuData.subtitleDataType == 0) {
        const uint64_t clockPts = lastPcr / 300;
        const int64_t clock = static_cast<int64_t>(clockPts);
        auto base = subtitleInfo.tmd == 0b1111 ? std::nullopt : subtitleBasePts(subtitleInfo);
        if (base && clockPts != 0 && *base > clock + static_cast<int64_t>(kMaxSubtitleLead90k)) {
            base = clock;
        }
        if (!base && clockPts != 0) {
            base = clock;
        }
        // The field cannot hold a time zero before PTS 0; the application
        // then sees the earliest PTS there is.
        if (base) {
            pts = *base > 0 ? static_cast<uint64_t>(*base) : 0;
        }
    }
    MmtTlv::AppDataTransport::Caption caption;
    caption.componentTag = mmtStream.getComponentTag();
    caption.dataType = mfuData.subtitleDataType;
    caption.tmd = subtitleInfo.tmd;
    caption.pts90k = pts;
    caption.languageCode = subtitleInfo.languageCode;
    caption.resolution = static_cast<uint8_t>(subtitleInfo.resolution);
    caption.referenceStartTimeSeconds = subtitleInfo.referenceStartTime.seconds;
    caption.referenceStartTimeFraction = subtitleInfo.referenceStartTime.fraction;
    caption.subtitleSequenceNumber = mfuData.subtitleSequenceNumber;
    caption.subsampleNumber = mfuData.subtitleSubsampleNumber;
    caption.lastSubsampleNumber = mfuData.subtitleLastSubsampleNumber;
    appDataTransport.onCaption(mmtStream.getPacketId(), caption, mfuData.data);
}

// The PTS that TTML time zero maps to, or nullopt when the stream signalled no
// usable reference time and the media clock has to stand in. It is negative
// when the PTS offset moves time zero before PTS 0 (an exported cut that
// starts after the program did); the cues are still placed from it, so it is
// not clamped here.
std::optional<int64_t> RemuxerHandler::subtitleBasePts(
    const MmtTlv::AdditionalAribSubtitleInfo& subtitleInfo) const {
    // reference_start_time is only carried when tmd is 0b0010. Every other
    // value leaves it zero-initialized, and a zero NTP timestamp converts to a
    // large negative PTS rather than to the epoch - which used to make every
    // cue fail a `pts < 0` check and disappear.
    if (subtitleInfo.tmd != 0b0010 || subtitleInfo.referenceStartTime.seconds == 0) {
        return std::nullopt;
    }

    const int64_t pts = subtitleInfo.referenceStartTime.toPtsValue();
    if (pts < 0) {
        return std::nullopt;
    }

    return pts - ptsOffset90k;
}

void RemuxerHandler::onPacketDrop(uint16_t packetId, const MmtTlv::MmtStream* mmtStream) {
    if (mmtStream) {
        ++mapCC[mmtStream->getMpeg2PacketId()];
        return;
    }

    switch (packetId) {
    case MmtTlv::MmtPacketId::MhEit:
        ++mapCC[ts::PID_EIT];
        break;
    case MmtTlv::MmtPacketId::MhSdt:
        ++mapCC[ts::PID_SDT];
        break;
    case MmtTlv::MmtPacketId::MhTot:
        ++mapCC[ts::PID_TOT];
        break;
    case MmtTlv::MmtPacketId::MhCdt:
        ++mapCC[ts::PID_CDT];
        break;
    }
}

RemuxerHandler::RemuxerHandler(MmtTlv::MmtTlvDemuxer& demuxer)
    : demuxer(demuxer) {
    duck.addStandards(ts::Standards::ISDB);
    duck.setDefaultCharsetOut(&aribRawByteCharset());
    appDataTransport.setSectionCallback([this](uint16_t serviceId, const uint8_t* data, size_t size) {
        writeAppDataSection(serviceId, data, size);
    });
}

void RemuxerHandler::setOutputCallback(OutputCallback cb) {
    outputCallback = std::move(cb);
}

void RemuxerHandler::onApplicationData(const MmtTlv::MmtStream& mmtStream, const MmtTlv::Mpu& mpu, const MmtTlv::DataUnit& dataUnit, const MmtTlv::MfuData& mfuData) {
    if (!config.appDataTransport) {
        return;
    }
    // Read here, not in the constructor: the BonDriver's handler is a global
    // that is built before the ini is loaded.
    appDataTransport.setItemResendInterval(static_cast<uint64_t>(config.appDataItemResendSeconds) * 90000);
    appDataTransport.onApplicationData(mmtStream, mpu, dataUnit, mfuData, appDataClock90k());
}

void RemuxerHandler::onApplicationTableSection(uint16_t packetId, const uint8_t* data, size_t size) {
    if (!config.appDataTransport) {
        return;
    }
    appDataTransport.onTableSection(packetId, data, size, appDataClock90k());
}

void RemuxerHandler::writeAppDataSection(uint16_t serviceId, const uint8_t* data, size_t size) {
    auto it = mapService2Pid.find(serviceId);
    if (it == mapService2Pid.end()) {
        return;
    }
    const uint16_t pid = appDataPid(it->second);

    auto section = std::make_shared<ts::Section>(data, size, pid, ts::CRC32::Validation::IGNORE);
    if (!section->isValid()) {
        return;
    }

    auto& cc = mapCC[pid];
    ts::OneShotPacketizer packetizer(duck, pid);
    packetizer.addSection(section);

    ts::TSPacketVector packets;
    packetizer.getPackets(packets);
    for (auto& packet : packets) {
        packet.setCC(cc & 0xF);
        cc++;

        if (outputCallback) {
            outputCallback(packet.b, packet.getHeaderSize() + packet.getPayloadSize());
        }
    }
}

void RemuxerHandler::writeStream(const MmtTlv::MmtStream& mmtStream, const MmtTlv::MfuData& mfuData, const std::vector<uint8_t>& streamData) {
    const auto pid = mmtStream.getMpeg2PacketId();
    if (pid > 0x1FFE) {
        return;
    }
    auto& pendingData = mapPesPendingData[pid];
    auto& cc = mapCC[pid];
    auto& packetIndex = mapPesPacketIndex[pid];
    auto& state = mapPesState[pid];
    size_t offset = 0;
    const bool beginNewPes =
        state != PesState::InFragment ||
        mfuData.isFirstFragment;

    if (beginNewPes) {
        constexpr AVRational tsTimeBase = { 1, 90000 };
        const auto& mmtTimeBase = mmtStream.getTimeBase();
        const AVRational timeBase = { mmtTimeBase.num, mmtTimeBase.den };

        uint64_t tsPts = MmtTlv::NOPTS_VALUE;
        uint64_t tsDts = MmtTlv::NOPTS_VALUE;

        if (!pendingData.empty()) {
            size_t flushOffset = 0;
            while (flushOffset < pendingData.size()) {
                ts::TSPacket packet;
                packet.init(pid, cc & 0xF, 0);
                ++cc;
                const size_t payloadSize = static_cast<size_t>(188 - packet.getHeaderSize());
                const size_t chunkSize = std::min(payloadSize, pendingData.size() - flushOffset);
                packet.setPayloadSize(chunkSize);
                auto source_view = std::span{ pendingData }.subspan(flushOffset, chunkSize);
                auto dest_view = std::span{ packet.b }.subspan(packet.getHeaderSize(), chunkSize);
                std::ranges::copy(source_view, dest_view.begin());
                flushOffset += chunkSize;
                if (outputCallback) {
                    outputCallback(packet.b, packet.getHeaderSize() + packet.getPayloadSize());
                }
            }
            pendingData.clear();
        }

        if ((mfuData.pts != MmtTlv::NOPTS_VALUE && mfuData.dts != MmtTlv::NOPTS_VALUE) && timeBase.den > 0) {
            tsPts = applyPtsOffset(av_rescale_q(mfuData.pts, timeBase, tsTimeBase), ptsOffset90k);
            tsDts = applyPtsOffset(av_rescale_q(mfuData.dts, timeBase, tsTimeBase), ptsOffset90k);
        }

        if (mmtStream.getAssetType() == MmtTlv::AssetType::hev1 && tsDts != MmtTlv::NOPTS_VALUE) {
            writePcr(tsDts);
        }

        std::vector<uint8_t> pesOutput;
        PESPacket pes;
        pes.setPts(tsPts);
        pes.setDts(tsDts);
        if (mfuData.isFirstFragment && mfuData.isLastFragment) {
            pes.setPayloadLength(streamData.size());
        }
        uint8_t streamId = componentTagToStreamId(mmtStream.getComponentTag());
        if (streamId == 0xBD) {
            if (mmtStream.getAssetType() == MmtTlv::AssetType::hev1) {
                streamId = 0xE0;
            }
            else if (mmtStream.getAssetType() == MmtTlv::AssetType::mp4a) {
                streamId = 0xC0;
            }
        }
        pes.setStreamId(streamId);
        if (mmtStream.getAssetType() == MmtTlv::AssetType::hev1 ||
            mmtStream.getAssetType() == MmtTlv::AssetType::mp4a) {
            pes.setDataAlignmentIndicator(true);
        }
        if (mmtStream.getAssetType() == MmtTlv::AssetType::mp4a) {
            pes.setStuffingByteLength(2);
        }
        pes.pack(pesOutput);

        // Reuse existing capacity to avoid reallocation.
        pendingData.clear();
        pendingData.insert(pendingData.end(), pesOutput.begin(), pesOutput.end());
        packetIndex = 0;

        state = PesState::InFragment;
    }

    // Wait for the first fragment to start generating a PES packet.
    if (state != PesState::InFragment) {
        return;
    }

    pendingData.insert(pendingData.end(), streamData.begin(), streamData.end());

    // Process pending data using the offset
    while (offset < pendingData.size()) {
        ts::TSPacket packet;
        packet.init(pid, cc & 0xF, 0);

        if (packetIndex == 0) {
            packet.setPUSI();
            if (mfuData.keyframe) {
                packet.setRandomAccessIndicator(true);
            }
        }

        const size_t payloadSize = static_cast<size_t>(188 - packet.getHeaderSize());
        const size_t remainingDataSize = pendingData.size() - offset;

        if (!mfuData.isLastFragment && payloadSize > remainingDataSize) {
            break;
        }

        ++cc;

        const size_t chunkSize = std::min(payloadSize, remainingDataSize);
        packet.setPayloadSize(chunkSize);

        // Copy data from buffer + offset to packet buffer.
        auto source_view = std::span{ pendingData }.subspan(offset, chunkSize);
        auto dest_view = std::span{ packet.b }.subspan(packet.getHeaderSize(), chunkSize);
        std::ranges::copy(source_view, dest_view.begin());

        offset += chunkSize;

        if (outputCallback) {
            outputCallback(packet.b, packet.getHeaderSize() + packet.getPayloadSize());
        }
        packetIndex++;
    }

    // Cleanup consumed data if any.
    if (offset > 0) {
        if (offset == pendingData.size()) {
            pendingData.clear();
        }
        else {
            // Remove consumed part from front.
            // Since we only do this when the buffer is not fully consumed (which typically means wait for more data),
            // and usually remaining data is small (less than a TS payload), this move is cheap.
            pendingData.erase(pendingData.begin(), pendingData.begin() + offset);
        }
    }
    if (mfuData.isLastFragment && pendingData.empty()) {
        state = PesState::Init;
    }
}

void RemuxerHandler::writePcr(uint64_t pcrBase90k) {
    if (pcrBase90k == MmtTlv::NOPTS_VALUE) {
        return;
    }
    // Keep PCR sparse but regular enough for DirectShow splitters. PCR is only
    // written when a clock source arrives, at least once per frame, so waiting
    // 50 ms stays within the 100 ms limit of ISO/IEC 13818-1 at broadcast frame rates.
    //
    // Two sources feed this: NTP packets and the video DTS. They run a little
    // apart, so a smaller value from the lagging source is not a clock step;
    // writing it would send PCR back and forth. Only a large step back is a
    // real discontinuity, and it is signalled as one.
    constexpr uint64_t kPcrMinInterval90k = 90 * 50;
    constexpr uint64_t kPcrDiscontinuity90k = 90 * 10000;
    bool discontinuity = false;
    if (lastWrittenPcr != 0) {
        if (pcrBase90k < lastWrittenPcr) {
            if (lastWrittenPcr - pcrBase90k < kPcrDiscontinuity90k) {
                return;
            }
            discontinuity = true;
        }
        else if (pcrBase90k < lastWrittenPcr + kPcrMinInterval90k) {
            return;
        }
    }

    auto& cc = mapCC[PCR_PID];
    ts::TSPacket packet;
    packet.init(PCR_PID, cc & 0xF, 0);
    cc++;

    packet.setPCR(pcrBase90k * 300, true);
    if (discontinuity) {
        packet.setDiscontinuityIndicator();
    }
    if (outputCallback) {
        outputCallback(packet.b, packet.getHeaderSize() + packet.getPayloadSize());
    }

    lastPcr = pcrBase90k * 300;
    lastWrittenPcr = pcrBase90k;
}

void RemuxerHandler::writeSubtitle(const MmtTlv::MmtStream& mmtStream, const B24SubtitleOutput& subtitle, std::optional<uint64_t> pts) {
    const auto& subtitleInfo = mmtStream.additionalAribSubtitleInfo();
    if (!subtitleInfo) {
        return;
    }

    const bool synchronized = mmtStream.isClosedCaption();
    if (!synchronized && !mmtStream.isSuperimposition()) {
        return;
    }

    subtitleDebugLog("writeSubtitle: tag=" + std::to_string(mmtStream.getComponentTag()) +
        " pts=" + (pts ? std::to_string(*pts) : std::string("none")) +
        " lastPcr=" + std::to_string(lastPcr) +
        " pesData.size=" + std::to_string(subtitle.pesData.size()));

    // Ensure management data is sent before statement data so that
    // libaribcaption has the language info it needs to accept statement
    // packets. Upstream drives writeCaptionManagementData() from onNtp()
    // alone, but NTP packets do not reach us on the BonDriver path (the
    // captures carry only header-compressed MMTP, no UDP port 123), so this
    // is the only source of management data there.
    //
    // Clamp to the media clock before feeding the throttle. A cue whose TTML
    // begin runs ahead of the clock would otherwise push
    // lastCaptionManagementDataPts into the future, suppressing the 0.5 s
    // cadence until the clock caught up - and management data belongs at the
    // current time anyway, not at a future caption's.
    if (pts) {
        uint64_t managementPts = *pts;
        if (const uint64_t clockPts = lastPcr / 300; clockPts != 0) {
            managementPts = std::min(managementPts, clockPts);
        }
        writeCaptionManagementData(managementPts);
    }

    std::vector<uint8_t> pesOutput;
    PESPacket pes;
    if (synchronized && pts) {
        pes.setPts(*pts);
    }

    pes.setStreamId(synchronized ? STREAM_ID_PRIVATE_STREAM_1 : STREAM_ID_PRIVATE_STREAM_2);
    pes.setPayload(&subtitle.pesData);
    pes.setPayloadLength(subtitle.pesData.size());
    if (synchronized) {
        pes.setPrivateData(&ccis);
        pes.setStuffingByteLength(1);
    }
    pes.pack(pesOutput);

    const auto pid = mmtStream.getMpeg2PacketId();
    subtitleDebugLog("writeSubtitle: pid=" + std::to_string(pid) + " pesOutput.size=" + std::to_string(pesOutput.size()));
    if (pid > 0x1FFE) {
        subtitleDebugLog("writeSubtitle: pid too large, skipping");
        return;
    }
    auto& cc = mapCC[pid];

    size_t payloadLength = pesOutput.size();
    int i = 0;
    while (payloadLength > 0) {
        ts::TSPacket packet;
        packet.init(pid, cc & 0xF, 0);
        ++cc;

        if (i == 0) {
            packet.setPUSI();
        }

        const size_t chunkSize = std::min(payloadLength, static_cast<size_t>(188 - packet.getHeaderSize()));
        packet.setPayloadSize(chunkSize);
        auto source_view = std::span{ pesOutput }.subspan(pesOutput.size() - payloadLength, chunkSize);
        auto dest_view = std::span{ packet.b }.subspan(packet.getHeaderSize(), chunkSize);
        std::ranges::copy(source_view, dest_view.begin());
        payloadLength -= chunkSize;

        if (outputCallback) {
            outputCallback(packet.b, packet.getHeaderSize() + packet.getPayloadSize());
        }
        ++i;
    }
}

void RemuxerHandler::writeCaptionManagementData(uint64_t pts) {
    // Write CaptionManagementData every 0.5 seconds. The two callers (NTP and
    // subtitle PTS) can disagree by a fraction of a second, so a small step
    // back is ignored rather than resetting the schedule; only a large step
    // back (a real clock discontinuity) restarts it.
    constexpr uint64_t kInterval90k = 90 * 500;
    constexpr uint64_t kDiscontinuity90k = 90 * 10000;
    if (lastCaptionManagementDataPts == 0) {
        lastCaptionManagementDataPts = pts;
    }
    else if (pts < lastCaptionManagementDataPts) {
        if (lastCaptionManagementDataPts - pts < kDiscontinuity90k) {
            return;
        }
        lastCaptionManagementDataPts = pts;
    }
    else if (pts < lastCaptionManagementDataPts + kInterval90k) {
        return;
    }
    else {
        lastCaptionManagementDataPts += kInterval90k;

        if (lastCaptionManagementDataPts + kInterval90k <= pts) {
            lastCaptionManagementDataPts = pts;
        }
    }

    for (const auto& stream : demuxer.mapStream) {
        if (stream.second.getAssetType() != MmtTlv::AssetType::stpp) {
            continue;
        }
        const auto& subtitleInfo = stream.second.additionalAribSubtitleInfo();
		if (!subtitleInfo) {
			continue;
		}

        B24::CaptionManagementData captionManagementData;
        B24::CaptionManagementData::Language language;
        language.languageCode = subtitleInfo->languageCode;
        language.format = 0b1000;
        language.dmf = subtitleInfo->dmf;

        captionManagementData.languages.push_back(language);
        B24::DataGroup dataGroup;
        dataGroup.setGroupData(captionManagementData);

        B24::PESData pesData(dataGroup);
        const bool synchronized = stream.second.isClosedCaption();
        if (!synchronized && !stream.second.isSuperimposition()) {
            continue;
        }
        pesData.SetPESType(synchronized ? B24::PESData::PESType::Synchronized : B24::PESData::PESType::Asynchronous);

        std::vector<uint8_t> packedPesData;
        pesData.pack(packedPesData);

        std::vector<uint8_t> pesOutput;
        PESPacket pes;
        if (synchronized) {
            pes.setPts(lastCaptionManagementDataPts);
        }
        pes.setStreamId(synchronized ? STREAM_ID_PRIVATE_STREAM_1 : STREAM_ID_PRIVATE_STREAM_2);
        pes.setPayload(&packedPesData);
        pes.setPayloadLength(packedPesData.size());
        if (synchronized) {
            pes.setPrivateData(&ccis);
            pes.setStuffingByteLength(1);
        }
        pes.pack(pesOutput);

        const auto pid = stream.second.getMpeg2PacketId();
        if (pid > 0x1FFE) {
            continue;
        }
        auto& cc = mapCC[pid];

        size_t payloadLength = pesOutput.size();
        int i = 0;
        while (payloadLength > 0) {
            ts::TSPacket packet;
            packet.init(pid, cc & 0xF, 0);
            ++cc;

            if (i == 0) {
                packet.setPUSI();
            }

            const size_t chunkSize = std::min(payloadLength, static_cast<size_t>(188 - packet.getHeaderSize()));
            packet.setPayloadSize(chunkSize);
            auto source_view = std::span{ pesOutput }.subspan(pesOutput.size() - payloadLength, chunkSize);
            auto dest_view = std::span{ packet.b }.subspan(packet.getHeaderSize(), chunkSize);
            std::ranges::copy(source_view, dest_view.begin());
            payloadLength -= chunkSize;

            if (outputCallback) {
                outputCallback(packet.b, packet.getHeaderSize() + packet.getPayloadSize());
            }
            ++i;
        }
    }
}

void RemuxerHandler::onMhBit(const MmtTlv::MhBit& mhBit) {
    ts::BIT tsBit(mhBit.versionNumber % 32, mhBit.currentNextIndicator);
    tsBit.original_network_id = mhBit.originalNetworkId;

    for (const auto& descriptor : mhBit.descriptors.list) {
        switch (descriptor->getDescriptorTag()) {
        case MmtTlv::MhSiParameterDescriptor::kDescriptorTag:
        {
            const auto* mmtDescriptor = static_cast<const MmtTlv::MhSiParameterDescriptor*>(descriptor.get());
            ts::SIParameterDescriptor tsDescriptor;
            tsDescriptor.parameter_version = mmtDescriptor->parameterVersion;

            struct tm tm;
            EITDecodeMjd(mmtDescriptor->updateTime, &tm.tm_year, &tm.tm_mon, &tm.tm_mday);
            if (!isValidMjdDate(tm.tm_year, tm.tm_mon, tm.tm_mday)) {
                break;
            }

            tsDescriptor.update_time = ts::Time(tm.tm_year, tm.tm_mon, tm.tm_mday, 0, 0);

            for (const auto& entry : mmtDescriptor->entries) {
                ts::SIParameterDescriptor::Entry tsEntry;
                tsEntry.table_id = convertTableId(entry.tableId);
                if (tsEntry.table_id == 0xFF) {
                    siParameterEntryDropCount++;
                    continue;
                }

                tsEntry.table_description.resize(entry.tableDescriptionByte.size());
                memcpy(tsEntry.table_description.data(), entry.tableDescriptionByte.data(), entry.tableDescriptionByte.size());
                tsDescriptor.entries.push_back(tsEntry);
            }

            tsBit.descs.add(duck, tsDescriptor);
            break;
        }
        default:
            noteUnconvertedDescriptor("BIT", descriptor->getDescriptorTag());
            break;
        }
    }

    for (const auto& broadcaster : mhBit.broadcasters) {
        auto& tsBroadcaster = tsBit.broadcasters[broadcaster.broadcasterId];

        for (const auto& descriptor : broadcaster.descriptors.list) {
            switch (descriptor->getDescriptorTag()) {
            // The related broadcaster descriptor has no satellite counterpart in
            // MPEG-2 TS. Writing it as an extended broadcaster descriptor made
            // every BS 4K broadcaster a terrestrial one whose terrestrial
            // broadcaster ID was the network ID, which BS BITs never carry and
            // which BML receivers reject as conflicting (web-bml logs
            // "tbid.length > 1" for every BIT). Leave it out, as 2K BS does.
            case MmtTlv::MhSiParameterDescriptor::kDescriptorTag:
            {
                const auto* mmtDescriptor = static_cast<const MmtTlv::MhSiParameterDescriptor*>(descriptor.get());
                ts::SIParameterDescriptor tsDescriptor;
                tsDescriptor.parameter_version = mmtDescriptor->parameterVersion;

                struct tm tm;
                EITDecodeMjd(mmtDescriptor->updateTime, &tm.tm_year, &tm.tm_mon, &tm.tm_mday);
                if (!isValidMjdDate(tm.tm_year, tm.tm_mon, tm.tm_mday)) {
                    break;
                }

                tsDescriptor.update_time = ts::Time(tm.tm_year, tm.tm_mon, tm.tm_mday, 0, 0);

                for (const auto& entry : mmtDescriptor->entries) {
                    ts::SIParameterDescriptor::Entry tsEntry;
                    tsEntry.table_id = convertTableId(entry.tableId);
                    if (tsEntry.table_id == 0xFF) {
                        siParameterEntryDropCount++;
                        continue;
                    }

                    tsEntry.table_description.resize(entry.tableDescriptionByte.size());
                    std::copy(entry.tableDescriptionByte.begin(), entry.tableDescriptionByte.end(), tsEntry.table_description.begin());
                    tsDescriptor.entries.push_back(tsEntry);
                }

                tsBroadcaster.descs.add(duck, tsDescriptor);
                break;
            }
            default:
                noteUnconvertedDescriptor("BIT broadcaster", descriptor->getDescriptorTag());
                break;
            }
        }

        tsBit.broadcasters[broadcaster.broadcasterId] = tsBroadcaster;
    }

    ts::BinaryTable table;
    tsBit.serialize(duck, table);

    auto& cc = mapCC[ts::PID_BIT];
    ts::OneShotPacketizer packetizer(duck, ts::PID_BIT);
    for (size_t i = 0; i < table.sectionCount(); i++) {
        const ts::SectionPtr& section = table.sectionAt(i);
        if (table.sectionCount() == 1) {
            section->setSectionNumber(mhBit.sectionNumber);
            section->setLastSectionNumber(mhBit.lastSectionNumber);
        }

        packetizer.addSection(section);
        ts::TSPacketVector packets;
        packetizer.getPackets(packets);
        for (auto& packet : packets) {
            packet.setCC(cc & 0xF);
            cc++;

            if (outputCallback) {
                outputCallback(packet.b, packet.getHeaderSize() + packet.getPayloadSize());
            }
        }
    }
}

void RemuxerHandler::onMhEit(const MmtTlv::MhEit& mhEit) {
    tsid = mhEit.tlvStreamId;

    ts::EIT tsEit(true, mhEit.isPf(), 0, mhEit.versionNumber % 32, true, mhEit.serviceId, mhEit.tlvStreamId, mhEit.originalNetworkId);
    for (const auto& mhEvent : mhEit.events) {
        if (!mhEvent) {
            continue;
        }

        ts::EIT::Event tsEvent(&tsEit);

        tm startTime = EITConvertStartTime(mhEvent->startTime);
        if (!isValidEITStartTime(startTime)) {
            eitEventDropCount++;
            continue;
        }
        tsEvent.start_time = ts::Time(startTime.tm_year + 1900, startTime.tm_mon + 1, startTime.tm_mday,
            startTime.tm_hour, startTime.tm_min, startTime.tm_sec);

        tsEvent.duration = std::chrono::seconds(EITConvertDuration(mhEvent->duration));
        tsEvent.running_status = convertRunningStatus(mhEvent->runningStatus);
        tsEvent.event_id = mhEvent->eventId;

        for (const auto& descriptor : mhEvent->descriptors.list) {
            switch (descriptor->getDescriptorTag()) {
            case MmtTlv::MhShortEventDescriptor::kDescriptorTag:
            {
                const auto* mmtDescriptor = static_cast<const MmtTlv::MhShortEventDescriptor*>(descriptor.get());
                auto tsDescriptor = DescriptorConverter<MmtTlv::MhShortEventDescriptor>::convert(*mmtDescriptor);
                if (tsDescriptor) {
                    tsEvent.descs.add(tsDescriptor->data(), tsDescriptor->size());
                }
                break;
            }
            case MmtTlv::MhExtendedEventDescriptor::kDescriptorTag:
            {
                const auto* mmtDescriptor = static_cast<const MmtTlv::MhExtendedEventDescriptor*>(descriptor.get());
                auto tsDescriptor = DescriptorConverter<MmtTlv::MhExtendedEventDescriptor>::convert(*mmtDescriptor);
                if (tsDescriptor) {
                    tsEvent.descs.add(tsDescriptor->data(), tsDescriptor->size());
                }
                break;
            }
            case MmtTlv::MhAudioComponentDescriptor::kDescriptorTag:
            {
                const auto* mmtDescriptor = static_cast<const MmtTlv::MhAudioComponentDescriptor*>(descriptor.get());
                auto tsDescriptor = DescriptorConverter<MmtTlv::MhAudioComponentDescriptor>::convert(*mmtDescriptor);

                tsEvent.descs.add(duck, tsDescriptor);
                break;
            }
            case MmtTlv::VideoComponentDescriptor::kDescriptorTag:
            {
                const auto* mmtDescriptor = static_cast<const MmtTlv::VideoComponentDescriptor*>(descriptor.get());
                auto tsDescriptor = DescriptorConverter<MmtTlv::VideoComponentDescriptor>::convert(*mmtDescriptor);

                tsEvent.descs.add(duck, tsDescriptor);
                break;
            }
            case MmtTlv::MhContentDescriptor::kDescriptorTag:
            {
                const auto* mmtDescriptor = static_cast<const MmtTlv::MhContentDescriptor*>(descriptor.get());
                auto tsDescriptor = DescriptorConverter<MmtTlv::MhContentDescriptor>::convert(*mmtDescriptor);

                tsEvent.descs.add(duck, tsDescriptor);
                break;
            }
            case MmtTlv::MhLinkageDescriptor::kDescriptorTag:
            {
                const auto* mmtDescriptor = static_cast<const MmtTlv::MhLinkageDescriptor*>(descriptor.get());
                auto tsDescriptor = DescriptorConverter<MmtTlv::MhLinkageDescriptor>::convert(*mmtDescriptor);

                tsEvent.descs.add(duck, tsDescriptor);
                break;
            }
            case MmtTlv::MhEventGroupDescriptor::kDescriptorTag:
            {
                const auto* mmtDescriptor = static_cast<const MmtTlv::MhEventGroupDescriptor*>(descriptor.get());
                auto tsDescriptor = DescriptorConverter<MmtTlv::MhEventGroupDescriptor>::convert(*mmtDescriptor);

                tsEvent.descs.add(duck, tsDescriptor);
                break;
            }
            case MmtTlv::MhParentalRatingDescriptor::kDescriptorTag:
            {
                const auto* mmtDescriptor = static_cast<const MmtTlv::MhParentalRatingDescriptor*>(descriptor.get());
                auto tsDescriptor = DescriptorConverter<MmtTlv::MhParentalRatingDescriptor>::convert(*mmtDescriptor);

                tsEvent.descs.add(duck, tsDescriptor);
                break;
            }
            case MmtTlv::MhSeriesDescriptor::kDescriptorTag:
            {
                const auto* mmtDescriptor = static_cast<const MmtTlv::MhSeriesDescriptor*>(descriptor.get());
                auto tsDescriptor = DescriptorConverter<MmtTlv::MhSeriesDescriptor>::convert(*mmtDescriptor);

                tsEvent.descs.add(duck, tsDescriptor);
                break;
            }
            case MmtTlv::ContentCopyControlDescriptor::kDescriptorTag:
            {
                const auto* mmtDescriptor = static_cast<const MmtTlv::ContentCopyControlDescriptor*>(descriptor.get());
                auto tsDescriptor = DescriptorConverter<MmtTlv::ContentCopyControlDescriptor>::convert(*mmtDescriptor);

                tsEvent.descs.add(duck, tsDescriptor);
                break;
            }
            case MmtTlv::MultimediaServiceInformationDescriptor::kDescriptorTag:
            {
                const auto* mmtDescriptor = static_cast<const MmtTlv::MultimediaServiceInformationDescriptor*>(descriptor.get());
                auto tsDescriptor = DescriptorConverter<MmtTlv::MultimediaServiceInformationDescriptor>::convert(*mmtDescriptor);

                tsEvent.descs.add(duck, tsDescriptor);
                break;
            }
            default:
                noteUnconvertedDescriptor("EIT", descriptor->getDescriptorTag());
                break;
            }
        }

        tsEit.events[tsEvent.event_id] = tsEvent;
    }

    // EITs table ID range in MMT/TLV:   0x8C ~ 0x9B
    // EITs table ID range in MPEG-2 TS: 0x50 ~ 0x5F
    if (!mhEit.isPf()) {
        if (mhEit.lastTableId < 0x8C || mhEit.lastTableId > 0x9B) {
            return;
        }
        tsEit.last_table_id = mhEit.lastTableId - 0x8C + 0x50;
    }

    ts::BinaryTable table;
    tsEit.serialize(duck, table);

    // One MH-EIT section carries one set of section numbers. If the events did
    // not fit into a single TS section, every section would go out claiming the
    // same section_number and a receiver would keep only one of them. Dropping
    // the table loses those events, so count it rather than failing silently.
    if (table.sectionCount() > 1) {
        eitSectionDropCount++;
        return;
    }

    auto& cc = mapCC[ts::PID_EIT];
    ts::OneShotPacketizer packetizer(duck, ts::PID_EIT);
    for (size_t i = 0; i < table.sectionCount(); i++) {
        const ts::SectionPtr& section = table.sectionAt(i);
        if (mhEit.isPf()) {
            section.get()->setTableId(0x4E);
        }
        else {
            section.get()->setTableId(mhEit.getTableId() - 0x8C + 0x50);
        }
        section.get()->setSectionNumber(mhEit.sectionNumber);
        section.get()->setLastSectionNumber(mhEit.lastSectionNumber);
        // TSDuck leaves segment_last_section_number at zero unless the sections
        // are reorganized, and a section outside its own segment is discarded by
        // receivers. Schedule sections carry over what MH-EIT said; p/f has no
        // segmentation, and the field is defined as equal to
        // last_section_number there.
        // (EIT payload: transport_stream_id, original_network_id,
        //  segment_last_section_number, last_table_id)
        section.get()->setUInt8(4, mhEit.isPf() ? mhEit.lastSectionNumber
                                                : mhEit.segmentLastSectionNumber);

        packetizer.addSection(section);
        ts::TSPacketVector packets;
        packetizer.getPackets(packets);
        for (auto& packet : packets) {
            packet.setCC(cc & 0xF);
            cc++;

            if (outputCallback) {
                outputCallback(packet.b, packet.getHeaderSize() + packet.getPayloadSize());
            }
        }
    }
}

void RemuxerHandler::onMhSdtActual(const MmtTlv::MhSdt& mhSdt) {
    if (mhSdt.services.empty()) {
        return;
    }

    tsid = mhSdt.tlvStreamId;

    ts::SDT tsSdt(true, mhSdt.versionNumber % 32, mhSdt.currentNextIndicator, mhSdt.tlvStreamId, mhSdt.originalNetworkId);
    for (const auto& service : mhSdt.services) {
        ts::SDT::ServiceEntry tsService(&tsSdt);
        tsService.EITs_present = service->eitScheduleFlag;
        tsService.EITpf_present = service->eitPresentFollowingFlag;
        tsService.running_status = convertRunningStatus(service->runningStatus);
        tsService.CA_controlled = service->freeCaMode;

        for (const auto& descriptor : service->descriptors.list) {
            switch (descriptor->getDescriptorTag()) {
            case MmtTlv::MhServiceDescriptor::kDescriptorTag:
            {
                const auto* mmtDescriptor = static_cast<const MmtTlv::MhServiceDescriptor*>(descriptor.get());
                auto tsDescriptor = DescriptorConverter<MmtTlv::MhServiceDescriptor>::convert(*mmtDescriptor);

                if (tsDescriptor) {
                    tsService.descs.add(tsDescriptor->data(), tsDescriptor->size());
                }
                break;
            }
            case MmtTlv::MhLogoTransmissionDescriptor::kDescriptorTag:
            {
                const auto* mmtDescriptor = static_cast<const MmtTlv::MhLogoTransmissionDescriptor*>(descriptor.get());
                auto tsDescriptor = DescriptorConverter<MmtTlv::MhLogoTransmissionDescriptor>::convert(*mmtDescriptor);

                tsService.descs.add(duck, tsDescriptor);
                break;
            }
            default:
                noteUnconvertedDescriptor("SDT", descriptor->getDescriptorTag());
                break;
            }
        }
        tsSdt.services[service->serviceId] = tsService;
    }

    ts::BinaryTable table;
    tsSdt.serialize(duck, table);

    auto& cc = mapCC[ts::PID_SDT];
    ts::OneShotPacketizer packetizer(duck, ts::PID_SDT);
    for (size_t i = 0; i < table.sectionCount(); i++) {
        const ts::SectionPtr& section = table.sectionAt(i);
        if (table.sectionCount() == 1) {
            section.get()->setSectionNumber(mhSdt.sectionNumber);
            section.get()->setLastSectionNumber(mhSdt.lastSectionNumber);
        }

        packetizer.addSection(section);
        ts::TSPacketVector packets;
        packetizer.getPackets(packets);
        for (auto& packet : packets) {
            packet.setCC(cc & 0xF);
            cc++;

            if (outputCallback) {
                outputCallback(packet.b, packet.getHeaderSize() + packet.getPayloadSize());
            }
        }
    }
}

void RemuxerHandler::onPlt(const MmtTlv::Plt& plt) {
    if (tsid == -1) {
        return;
    }

    ts::PAT pat(plt.version % 32, true, tsid);
    mapService2Pid.clear();

    for (auto& item : plt.entries) {
        uint16_t serviceId = 0;
        if (item.mmtPackageIdByte.size() >= 2) {
            std::memcpy(&serviceId, item.mmtPackageIdByte.data(), 2);
            serviceId = MmtTlv::Common::swapEndian16(serviceId);
        }

        if (item.locationInfos.locationType != 0) {
            continue;
        }

        const uint16_t pmtPid = pmtPidForService(serviceId);
        if (pmtPid > 0x1FFE) {
            break;
        }
        pat.pmts[serviceId] = pmtPid;
        mapService2Pid[serviceId] = pmtPid;
    }

    ts::BinaryTable table;
    pat.serialize(duck, table);

    auto& cc = mapCC[ts::PID_PAT];
    ts::OneShotPacketizer packetizer(duck, ts::PID_PAT);

    for (size_t i = 0; i < table.sectionCount(); i++) {
        const ts::SectionPtr& section = table.sectionAt(i);
        packetizer.addSection(section);

        ts::TSPacketVector packets;
        packetizer.getPackets(packets);
        for (auto& packet : packets) {
            packet.setCC(cc & 0xF);
            cc++;

            if (outputCallback) {
                outputCallback(packet.b, packet.getHeaderSize() + packet.getPayloadSize());
            }
        }
    }
}

uint16_t RemuxerHandler::pmtPidForService(uint16_t serviceId) {
    if (auto it = assignedPmtPids.find(serviceId); it != assignedPmtPids.end()) {
        return it->second;
    }
    uint16_t pid = 0x1000;
    while (pid <= 0x1FFE && std::any_of(assignedPmtPids.begin(), assignedPmtPids.end(),
        [pid](const auto& entry) { return entry.second == pid; })) {
        ++pid;
    }
    if (pid <= 0x1FFE) {
        assignedPmtPids[serviceId] = pid;
    }
    return pid;
}

void RemuxerHandler::noteAssetLeftOut(uint16_t serviceId, uint16_t packetId, uint32_t assetType, const char* reason) {
    leftOutAssets[{ serviceId, packetId }] = { assetType, reason };
}

void RemuxerHandler::onMpt(const MmtTlv::Mpt& mpt) {
    uint16_t serviceId = 0;
    if (mpt.mmtPackageIdByte.size() >= 2) {
        std::memcpy(&serviceId, mpt.mmtPackageIdByte.data(), 2);
        serviceId = MmtTlv::Common::swapEndian16(serviceId);
    }

    // Routing must follow the MPT even before the PLT gives the service a PMT.
    appDataTransport.onMpt(serviceId, mpt);

    auto it = mapService2Pid.find(serviceId);
    if (it == mapService2Pid.end()) {
        return;
    }

    uint16_t pid = it->second;

    ts::PMT tsPmt(mpt.version % 32, true, serviceId, PCR_PID);

    // For VLC to recognize as ARIB standard
    ts::CADescriptor caDescriptor(5, 0x0901);
    tsPmt.descs.add(duck, caDescriptor);

    for (auto& asset : mpt.assets) {
        for (const auto& locationInfo : asset.locationInfos) {
            if (locationInfo.locationType == 0) {
                if (!isIndexedAssetType(asset.assetType)) {
                    noteAssetLeftOut(serviceId, locationInfo.packetId, asset.assetType, "unsupported asset type");
                    continue;
                }
                const MmtTlv::MmtStream* mmtStream = demuxer.getStream(locationInfo.packetId);
                if (!mmtStream) {
                    continue;
                }

                if (mmtStream->getComponentTag() == -1) {
                    noteAssetLeftOut(serviceId, locationInfo.packetId, asset.assetType, "no component tag");
                    continue;
                }

                if (mmtStream->getMpeg2PacketId() > 0x1FFE) {
                    noteAssetLeftOut(serviceId, locationInfo.packetId, asset.assetType, "no free PID");
                    continue;
                }

                // Captions are 0x30-0x37 and superimpositions 0x38-0x3F (ARIB
                // STD-B60). Both are written as PES (writeSubtitle), so both
                // belong in the PMT: receivers look the superimposition PID up
                // here, and recorders keep only the PIDs listed.
                if (asset.assetType == MmtTlv::AssetType::stpp &&
                    !mmtStream->isClosedCaption() && !mmtStream->isSuperimposition()) {
                    noteAssetLeftOut(serviceId, locationInfo.packetId, asset.assetType, "component tag outside the caption ranges");
                    continue;
                }

                int streamType = assetType2streamType(asset.assetType);
                if (streamType == 0) {
                    // aapp: indexed by the demuxer, but has no MPEG-2 TS
                    // equivalent, so it is not carried into the PMT.
                    noteAssetLeftOut(serviceId, locationInfo.packetId, asset.assetType,
                        config.appDataTransport ? "no ES of its own; carried on the app data PID" : "app data transport is off");
                    continue;
                }

                if (streamType == StreamType::AUDIO_AAC) {
                    // ADTS conversion for 22.2ch is not implemented.
                    if (mmtStream->is22_2chAudio()) {
                        streamType = StreamType::AUDIO_AAC_LATM;
                    }
                }

                if (asset.assetType == MmtTlv::AssetType::mp4a) {
                    subtitleDebugLog(
                        "PMT audio stream"
                        " pid=" + std::to_string(mmtStream->getMpeg2PacketId()) +
                        " componentTag=" + std::to_string(mmtStream->getComponentTag()) +
                        " streamType=0x" + [&]() {
                            char buf[16];
                            std::snprintf(buf, sizeof(buf), "%02X", streamType);
                            return std::string(buf);
                        }() +
                        " is22_2=" + std::to_string(mmtStream->is22_2chAudio()));
                }

                ts::PMT::Stream stream(&tsPmt, streamType);

                if (asset.assetType == MmtTlv::AssetType::hev1) {
                    ts::RegistrationDescriptor descriptor;
                    descriptor.format_identifier = 0x48455643; // HEVC
                    stream.descs.add(duck, descriptor);
                }

                for (const auto& descriptor : asset.descriptors.list) {
                    switch (descriptor->getDescriptorTag()) {
                    case MmtTlv::MhStreamIdentificationDescriptor::kDescriptorTag:
                    {
                        const auto* mmtDescriptor = static_cast<const MmtTlv::MhStreamIdentificationDescriptor*>(descriptor.get());

                        if (asset.assetType == MmtTlv::AssetType::stpp) {
                            stream.descs.add(duck, ts::StreamIdentifierDescriptor(static_cast<uint8_t>(mmtDescriptor->componentTag)));
                        } else {
                            auto tsDescriptor = DescriptorConverter<MmtTlv::MhStreamIdentificationDescriptor>::convert(*mmtDescriptor);
                            stream.descs.add(duck, tsDescriptor);
                        }
                        break;
                    }
                    }
                }

                if (asset.assetType == MmtTlv::AssetType::stpp) {
                    ts::DataComponentDescriptor descriptor;
                    descriptor.data_component_id = 0x0008;
                    descriptor.additional_data_component_info.push_back(mmtStream->isClosedCaption() ? 0x3D : 0x3C);
                    stream.descs.add(duck, descriptor);
                }

                tsPmt.streams[mmtStream->getMpeg2PacketId()] = stream;
            }
        }
    }

    for (const auto& descriptor : mpt.descriptors.list) {
        switch (descriptor->getDescriptorTag()) {
        case MmtTlv::AccessControlDescriptor::kDescriptorTag:
        {
            const auto* mmtDescriptor = static_cast<const MmtTlv::AccessControlDescriptor*>(descriptor.get());
            auto tsDescriptor = DescriptorConverter<MmtTlv::AccessControlDescriptor>::convert(*mmtDescriptor);

            tsPmt.descs.add(duck, tsDescriptor);
            break;
        }
        case MmtTlv::ContentCopyControlDescriptor::kDescriptorTag:
        {
            const auto* mmtDescriptor = static_cast<const MmtTlv::ContentCopyControlDescriptor*>(descriptor.get());
            auto tsDescriptor = DescriptorConverter<MmtTlv::ContentCopyControlDescriptor>::convert(*mmtDescriptor);

            tsPmt.descs.add(duck, tsDescriptor);
            break;
        }
        default:
            noteUnconvertedDescriptor("PMT", descriptor->getDescriptorTag());
            break;
        }
    }

    if (config.appDataTransport && appDataTransport.carriesAppData(serviceId)) {
        // Data broadcasting and captions as private sections. No stream identifier
        // descriptor: web-bml only looks at components that have one.
        ts::PMT::Stream stream(&tsPmt, StreamType::PRIVATE_SECTION);
        ts::RegistrationDescriptor descriptor;
        descriptor.format_identifier = MmtTlv::AppDataTransport::kFormatIdentifier;
        stream.descs.add(duck, descriptor);
        tsPmt.streams[appDataPid(pid)] = stream;
    }

    ts::BinaryTable table;
    tsPmt.serialize(duck, table);

    auto& cc = mapCC[pid];
    ts::OneShotPacketizer packetizer(duck, pid);

    for (size_t i = 0; i < table.sectionCount(); i++) {
        const ts::SectionPtr& section = table.sectionAt(i);
        packetizer.addSection(section);

        ts::TSPacketVector packets;
        packetizer.getPackets(packets);
        for (auto& packet : packets) {
            packet.setCC(cc & 0xF);
            cc++;

            if (outputCallback) {
                outputCallback(packet.b, packet.getHeaderSize() + packet.getPayloadSize());
            }
        }
    }
}

void RemuxerHandler::onMhTot(const MmtTlv::MhTot& mhTot) {
    struct tm startTime = EITConvertStartTime(mhTot.jstTime);
    if (!isValidEITStartTime(startTime)) {
        return;
    }
    ts::Time time(startTime.tm_year + 1900, startTime.tm_mon + 1, startTime.tm_mday,
        startTime.tm_hour, startTime.tm_min, startTime.tm_sec);
    ts::TOT tot(time);

    ts::BinaryTable table;
    tot.serialize(duck, table);

    auto& cc = mapCC[ts::PID_TOT];
    ts::OneShotPacketizer packetizer(duck, ts::PID_TOT);

    for (size_t i = 0; i < table.sectionCount(); i++) {
        const ts::SectionPtr& section = table.sectionAt(i);

        packetizer.addSection(section);

        ts::TSPacketVector packets;
        packetizer.getPackets(packets);
        for (auto& packet : packets) {
            packet.setCC(cc & 0xF);
            cc++;

            if (outputCallback) {
                outputCallback(packet.b, packet.getHeaderSize() + packet.getPayloadSize());
            }
        }
    }
}

void RemuxerHandler::onMhCdt(const MmtTlv::MhCdt& mhCdt) {
    ts::CDT cdt(mhCdt.versionNumber % 32, mhCdt.currentNextIndicator);
    cdt.original_network_id = mhCdt.originalNetworkId;
    cdt.download_data_id = mhCdt.downloadDataId;
    cdt.data_type = mhCdt.dataType;
    cdt.data_module.resize(mhCdt.dataModuleByte.size());
    std::copy(mhCdt.dataModuleByte.begin(), mhCdt.dataModuleByte.end(), cdt.data_module.begin());

    ts::BinaryTable table;
    cdt.serialize(duck, table);

    auto& cc = mapCC[ts::PID_CDT];
    ts::OneShotPacketizer packetizer(duck, ts::PID_CDT);

    for (size_t i = 0; i < table.sectionCount(); i++) {
        const ts::SectionPtr& section = table.sectionAt(i);
        if (table.sectionCount() == 1) {
            section.get()->setSectionNumber(mhCdt.sectionNumber);
            section.get()->setLastSectionNumber(mhCdt.lastSectionNumber);
        }
        packetizer.addSection(section);

        ts::TSPacketVector packets;
        packetizer.getPackets(packets);
        for (auto& packet : packets) {
            packet.setCC(cc & 0xF);
            cc++;

            if (outputCallback) {
                outputCallback(packet.b, packet.getHeaderSize() + packet.getPayloadSize());
            }
        }
    }
}

void RemuxerHandler::onNit(const MmtTlv::Nit& nit) {
    ts::NIT tsNit(true, nit.versionNumber % 32, nit.currentNextIndicator, nit.networkId);

    for (const auto& descriptor : nit.descriptors.list) {
        switch (descriptor->getDescriptorTag()) {
        case MmtTlv::NetworkNameDescriptor::kDescriptorTag:
        {
            const auto* mmtDescriptor = static_cast<const MmtTlv::NetworkNameDescriptor*>(descriptor.get());
            auto tsDescriptor = DescriptorConverter<MmtTlv::NetworkNameDescriptor>::convert(*mmtDescriptor);

            if (tsDescriptor) {
                tsNit.descs.add(tsDescriptor->data(), tsDescriptor->size());
            }
            break;
        }
        default:
            noteUnconvertedDescriptor("NIT", descriptor->getDescriptorTag());
            break;
        }
    }

    for (const auto& item : nit.entries) {
        ts::TransportStreamId tsid(item.tlvStreamId, item.originalNetworkId);
        tsNit.transports[tsid];

        for (auto& descriptor : item.descriptors.list) {
            switch (descriptor->getDescriptorTag()) {
            case MmtTlv::ServiceListDescriptor::kDescriptorTag:
            {
                const auto* mmtDescriptor = static_cast<const MmtTlv::ServiceListDescriptor*>(descriptor.get());
                auto tsDescriptor = DescriptorConverter<MmtTlv::ServiceListDescriptor>::convert(*mmtDescriptor);

                tsNit.transports[tsid].descs.add(duck, tsDescriptor);
                break;
            }
            default:
                noteUnconvertedDescriptor("NIT transport", descriptor->getDescriptorTag());
                break;
            }
        }
    }

    ts::BinaryTable table;
    tsNit.serialize(duck, table);

    auto& cc = mapCC[ts::PID_NIT];
    ts::OneShotPacketizer packetizer(duck, ts::PID_NIT);

    for (size_t i = 0; i < table.sectionCount(); i++) {
        const ts::SectionPtr& section = table.sectionAt(i);
        if (table.sectionCount() == 1) {
            section->setSectionNumber(nit.sectionNumber);
            section->setLastSectionNumber(nit.lastSectionNumber);
        }
        packetizer.addSection(section);

        ts::TSPacketVector packets;
        packetizer.getPackets(packets);
        for (auto& packet : packets) {
            packet.setCC(cc & 0xF);
            cc++;

            if (outputCallback) {
                outputCallback(packet.b, packet.getHeaderSize() + packet.getPayloadSize());
            }
        }
    }
}

void RemuxerHandler::onNtp(const MmtTlv::NTPv4& ntp) {
    const int64_t rawPcr = ntp.transmit_timestamp.toPcrValue();
    if (rawPcr >= 0) {
        writePcr(applyPtsOffset(static_cast<uint64_t>(rawPcr) / 300, ptsOffset90k));
    }

    const int64_t rawPts = ntp.transmit_timestamp.toPtsValue();
    if (rawPts >= 0) {
        writeCaptionManagementData(applyPtsOffset(static_cast<uint64_t>(rawPts), ptsOffset90k));
    }
}

void RemuxerHandler::printConversionReport(std::ostream& out) const {
    out << "Conversion:\n";
    out << " - Subtitle documents converted: " << subtitleDocumentCount << ", PES written: " << subtitlePesCount << "\n";

    const auto printDrop = [&](const char* name, uint64_t count) {
        if (count > 0) {
            out << " - " << name << ": " << count << "\n";
        }
    };
    printDrop("Audio frames dropped (ADTS conversion failed)", adtsDropCount);
    printDrop("Subtitle documents dropped (no timeline anchor)", subtitleTimelineDropCount);
    printDrop("Subtitle documents dropped (DRCS glyphs never arrived)", subtitlePendingDropCount);
    printDrop("Subtitle units dropped (not ARIB-TTML)", subtitleOtherFormatDropCount);
    printDrop("EIT tables dropped (too large for one TS section)", eitSectionDropCount);
    printDrop("EIT events dropped (invalid start time)", eitEventDropCount);
    printDrop("SI parameter entries dropped (table has no TS counterpart)", siParameterEntryDropCount);

    if (!leftOutAssets.empty()) {
        out << "Assets not carried as an elementary stream:\n";
        for (const auto& [key, asset] : leftOutAssets) {
            char line[64];
            std::snprintf(line, sizeof(line), " - service 0x%04x packet_id 0x%04x %c%c%c%c: ", key.first, key.second,
                static_cast<char>((asset.assetType >> 24) & 0xFF), static_cast<char>((asset.assetType >> 16) & 0xFF),
                static_cast<char>((asset.assetType >> 8) & 0xFF), static_cast<char>(asset.assetType & 0xFF));
            out << line << asset.reason << "\n";
        }
    }

    if (!unconvertedDescriptors.empty()) {
        out << "Descriptors with no TS conversion:\n";
        for (const auto& [key, count] : unconvertedDescriptors) {
            char line[32];
            std::snprintf(line, sizeof(line), " tag 0x%04x: ", key.second);
            out << " - " << key.first << line << count << "\n";
        }
    }
}

void RemuxerHandler::clear() {
    mapService2Pid.clear();
    assignedPmtPids.clear();
    mapCC.clear();
    mapPesPendingData.clear();
    mapPesPacketIndex.clear();
    mapPesState.clear();
    mapSubtitleDrcsGlyphs.clear();
    mapPendingSubtitleTtml.clear();
    appDataTransport.clear();
    tsid = -1;
    lastPcr = 0;
    lastWrittenPcr = 0;
    lastCaptionManagementDataPts = 0;
    ptsOffset90k = 0;
}
