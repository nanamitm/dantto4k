#pragma once
#include <algorithm>
#include <string>
#include "accessControlDescriptor.h"
#include "contentCopyControlDescriptor.h"
#include "mhAudioComponentDescriptor.h"
#include "mhContentDescriptor.h"
#include "mhEit.h"
#include "mhEventGroupDescriptor.h"
#include "mhExtendedEventDescriptor.h"
#include "mhLinkageDescriptor.h"
#include "mhLogoTransmissionDescriptor.h"
#include "mhParentalRatingDescriptor.h"
#include "mhSeriesDescriptor.h"
#include "mhShortEventDescriptor.h"
#include "mhSiParameterDescriptor.h"
#include "mhStreamIdentificationDescriptor.h"
#include "mhApplicationBoundaryAndPermissionDescriptor.h"
#include "mmtTableBase.h"
#include "multimediaServiceInformationDescriptor.h"
#include "networkNameDescriptor.h"
#include "relatedBroadcasterDescriptor.h"
#include "serviceListDescriptor.h"
#include "videoComponentDescriptor.h"
#include "mhServiceDescriptor.h"
#include "aribTextEncoder.h"
#include "timeUtil.h"
#include "mhApplicationDescriptor.h"

// TSDuck re-encodes descriptor strings with the context's output charset,
// which is the DVB one - it would prefix 0x15 and send UTF-8, or drop every
// byte from 0x80 up. ARIB text is encoded here instead and carried through
// unchanged: each UString character holds one already encoded byte.
class AribRawByteCharset final : public ts::Charset {
public:
    bool decode(ts::UString& str, const uint8_t* data, size_t size) const override {
        str.clear();
        str.reserve(size);
        for (size_t i = 0; i < size; ++i) {
            str.push_back(static_cast<ts::UChar>(data[i]));
        }
        return true;
    }
    bool canEncode(const ts::UString& str, size_t start = 0, size_t count = ts::NPOS) const override {
        const size_t end = start + std::min(count, str.size() - std::min(start, str.size()));
        for (size_t i = start; i < end; ++i) {
            if (str[i] > 0xFF) {
                return false;
            }
        }
        return true;
    }
    size_t encode(uint8_t*& buffer, size_t& size, const ts::UString& str, size_t start = 0, size_t count = ts::NPOS) const override {
        size_t done = 0;
        for (size_t i = start; i < str.size() && done < count && size > 0; ++i, ++done) {
            if (str[i] > 0xFF) {
                continue;
            }
            *buffer++ = static_cast<uint8_t>(str[i]);
            --size;
        }
        return done;
    }
};

// Never destroyed: ts::Charset unregisters itself on destruction, and at
// exit TSDuck's charset repository may already be gone.
inline const AribRawByteCharset& aribRawByteCharset() {
    static const AribRawByteCharset* const charset = new AribRawByteCharset();
    return *charset;
}

// UTF-8 text from an MMT descriptor as ARIB bytes, for a TSDuck descriptor
// serialized with aribRawByteCharset().
inline ts::UString toAribDescriptorText(const std::string& utf8) {
    const std::string encoded = arib::text::encode(utf8);
    ts::UString text;
    text.reserve(encoded.size());
    for (unsigned char byte : encoded) {
        text.push_back(static_cast<ts::UChar>(byte));
    }
    return text;
}

constexpr uint8_t convertVideoComponentType(uint8_t videoResolution, uint8_t videoAspectRatio) {
    if (videoResolution > 7) {
        return 0;
    }

    uint8_t tsVideoResolutions[] = { 0x00, 0xF0, 0xD0, 0xA0, 0xC0, 0xE0, 0x90, 0x80 };
    uint8_t videoComponentType = tsVideoResolutions[videoResolution] + videoAspectRatio;

    return videoComponentType;
}

template <typename Src>
struct DescriptorConverter;

template <>
struct DescriptorConverter<MmtTlv::MhShortEventDescriptor> {
    static std::optional<std::vector<uint8_t>> convert(const MmtTlv::MhShortEventDescriptor& mmtDescriptor) {
        std::string eventNameBlock = arib::text::encode(mmtDescriptor.eventName);
        std::string textBlock = arib::text::encode(mmtDescriptor.text);

        if (eventNameBlock.size() > 257) {
            return std::nullopt;
        }

        size_t descriptorLength = 1 // descriptor_tag
            + 1 // descriptor_length
            + 3 // language
            + 1 // event_name_length
            + eventNameBlock.size() // event_name
            + 1 // text_length
            + textBlock.size(); // text

        // cut the text if the descriptor length is exceeded (at UTF-8 codepoint boundary before ARIB encoding)
        if (descriptorLength > 257) {
            const size_t fixedLength = descriptorLength - textBlock.size();
            if (fixedLength > 257) {
                return std::nullopt;
            }

            const size_t maxTextBytes = 257 - fixedLength;
            std::string truncatedUtf8 = mmtDescriptor.text;
            while (!truncatedUtf8.empty() && textBlock.size() > maxTextBytes) {
                size_t pos = truncatedUtf8.size() - 1;
                while (pos > 0 && (static_cast<unsigned char>(truncatedUtf8[pos]) & 0xC0) == 0x80) {
                    --pos;
                }
                truncatedUtf8.resize(pos);
                textBlock = arib::text::encode(truncatedUtf8);
            }
            if (textBlock.size() > maxTextBytes) {
                textBlock.clear();
            }

            descriptorLength = 1 // descriptor_tag
                + 1 // descriptor_length
                + 3 // language
                + 1 // event_name_length
                + eventNameBlock.size() // event_name
                + 1 // text_length
                + textBlock.size();
        }

        std::vector<uint8_t> tsDescriptor(descriptorLength);
        tsDescriptor[0] = 0x4D; // descriptor_tag
        tsDescriptor[1] = static_cast<uint8_t>(descriptorLength) - 2; // descriptor_length

        memcpy(&tsDescriptor[2], mmtDescriptor.language, 3); // language

        tsDescriptor[5] = static_cast<uint8_t>(eventNameBlock.size()); // event_name_length
        if (eventNameBlock.size()) {
            memcpy(&tsDescriptor[6], eventNameBlock.data(), eventNameBlock.size()); // event_name
        }

        tsDescriptor[6 + eventNameBlock.size()] = static_cast<uint8_t>(textBlock.size()); // text_length
        if (textBlock.size()) {
            memcpy(&tsDescriptor[6 + eventNameBlock.size() + 1], textBlock.data(), textBlock.size()); // text
        }

        return tsDescriptor;
    }
};

template <>
struct DescriptorConverter<MmtTlv::MhExtendedEventDescriptor> {
    static std::optional<std::vector<uint8_t>> convert(const MmtTlv::MhExtendedEventDescriptor& mmtDescriptor) {
        std::string textBlock = arib::text::encode(mmtDescriptor.textChar);

        if (textBlock.size() > 255) {
            return std::nullopt;
        }

        std::vector<std::string> aribItemDescriptionChars;
        std::vector<std::string> aribItemChars;

        size_t descriptorLength = 1 // descriptor_tag
            + 1 // descriptor_length
            + 1 // descriptorNumber | lastDescriptorNumber
            + 3 // language
            + 1; // length_of_items

        size_t itemsLength = 0;
        for (const auto& item : mmtDescriptor.entries) {
            std::string itemDescriptionCharBlock = arib::text::encode(item.itemDescriptionChar);
            std::string itemCharBlock = arib::text::encode(item.itemChar);

            if (itemDescriptionCharBlock.size() > 255) {
                return std::nullopt;
            }

            if (itemCharBlock.size() > 255) {
                return std::nullopt;
            }

            aribItemDescriptionChars.push_back(itemDescriptionCharBlock);
            aribItemChars.push_back(itemCharBlock);

            itemsLength += 1 + itemDescriptionCharBlock.size() + 1 + itemCharBlock.size();
        }

        if (itemsLength > 255) {
            return std::nullopt;
        }

        descriptorLength += itemsLength
            + 1 // text_length
            + textBlock.size(); // text

        if (descriptorLength > 255) {
            return std::nullopt;
        }

        std::vector<uint8_t> tsDescriptor(descriptorLength);
        tsDescriptor[0] = 0x4E;
        tsDescriptor[1] = static_cast<uint8_t>(descriptorLength) - 2;
        tsDescriptor[2] = (mmtDescriptor.descriptorNumber & 0b1111) << 4 | (mmtDescriptor.lastDescriptorNumber & 0b1111);
        memcpy(&tsDescriptor[3], mmtDescriptor.language, 3);

        tsDescriptor[6] = static_cast<uint8_t>(itemsLength);

        size_t pos = 0;
        for (size_t i = 0; i < mmtDescriptor.entries.size(); ++i) {
            tsDescriptor[7 + pos] = static_cast<uint8_t>(aribItemDescriptionChars[i].size());
            pos++;

            if (aribItemDescriptionChars[i].size()) {
                memcpy(&tsDescriptor[7 + pos], aribItemDescriptionChars[i].data(), aribItemDescriptionChars[i].size());
                pos += aribItemDescriptionChars[i].size();
            }

            tsDescriptor[7 + pos] = static_cast<uint8_t>(aribItemChars[i].size());
            pos++;

            if (aribItemChars[i].size()) {
                memcpy(&tsDescriptor[7 + pos], aribItemChars[i].data(), aribItemChars[i].size());
                pos += aribItemChars[i].size();
            }
        }

        tsDescriptor[7 + pos] = static_cast<uint8_t>(textBlock.size());
        pos++;

        if (textBlock.size()) {
            memcpy(&tsDescriptor[7 + pos], textBlock.data(), textBlock.size());
        }

        return tsDescriptor;
    }
};

template <>
struct DescriptorConverter<MmtTlv::MhAudioComponentDescriptor> {
    static ts::AudioComponentDescriptor convert(const MmtTlv::MhAudioComponentDescriptor& mmtDescriptor) {
        ts::AudioComponentDescriptor tsDescriptor;
        tsDescriptor.stream_content = 2; // audio
        tsDescriptor.component_type = mmtDescriptor.componentType;
        tsDescriptor.component_tag = static_cast<uint8_t>(mmtDescriptor.componentTag);
        tsDescriptor.stream_type = 0x0F; // ISO/IEC13818-7 audio
        tsDescriptor.simulcast_group_tag = mmtDescriptor.simulcastGroupTag;
        if (mmtDescriptor.esMultiLingualFlag) {
            tsDescriptor.ISO_639_language_code_2 = ts::UString::FromUTF8(mmtDescriptor.language2);
        }

        tsDescriptor.main_component = mmtDescriptor.mainComponentFlag;
        tsDescriptor.quality_indicator = mmtDescriptor.qualityIndicator;
        tsDescriptor.sampling_rate = mmtDescriptor.samplingRate;
        tsDescriptor.ISO_639_language_code = ts::UString::FromUTF8(mmtDescriptor.language1);

        tsDescriptor.text = toAribDescriptorText(mmtDescriptor.text);
        return tsDescriptor;
    }
};

template <>
struct DescriptorConverter<MmtTlv::VideoComponentDescriptor> {
    static ts::ComponentDescriptor convert(const MmtTlv::VideoComponentDescriptor& mmtDescriptor) {
        ts::ComponentDescriptor tsDescriptor;
        tsDescriptor.stream_content = 1; // video
        tsDescriptor.component_type = convertVideoComponentType(mmtDescriptor.videoResolution, mmtDescriptor.videoAspectRatio);
        tsDescriptor.component_tag = static_cast<uint8_t>(mmtDescriptor.componentTag);
        tsDescriptor.language_code = ts::UString::FromUTF8(mmtDescriptor.language);
        tsDescriptor.text = toAribDescriptorText(mmtDescriptor.text);
        return tsDescriptor;
    }
};

template <>
struct DescriptorConverter<MmtTlv::MhContentDescriptor> {
    static ts::ContentDescriptor convert(const MmtTlv::MhContentDescriptor& mmtDescriptor) {
        ts::ContentDescriptor tsDescriptor;

        for (auto& item : mmtDescriptor.entries) {
            ts::ContentDescriptor::Entry entry;
            entry.content_nibble_level_1 = item.contentNibbleLevel1;
            entry.content_nibble_level_2 = item.contentNibbleLevel2;
            entry.user_nibble_1 = item.userNibble1;
            entry.user_nibble_2 = item.userNibble2;
            tsDescriptor.entries.push_back(entry);
        }
        return tsDescriptor;
    }
};

template <>
struct DescriptorConverter<MmtTlv::MhLinkageDescriptor> {
    static ts::LinkageDescriptor convert(const MmtTlv::MhLinkageDescriptor& mmtDescriptor) {
        ts::LinkageDescriptor tsDescriptor(mmtDescriptor.tlvStreamId, mmtDescriptor.originalNetworkId, mmtDescriptor.serviceId, mmtDescriptor.linkageType);
        return tsDescriptor;
    }
};

template <>
struct DescriptorConverter<MmtTlv::MhEventGroupDescriptor> {
    static ts::EventGroupDescriptor convert(const MmtTlv::MhEventGroupDescriptor& mmtDescriptor) {
        ts::EventGroupDescriptor tsDescriptor;
        tsDescriptor.group_type = mmtDescriptor.groupType;

        for (const auto& event : mmtDescriptor.events) {
            ts::EventGroupDescriptor::ActualEvent actualEvent;
            actualEvent.service_id = event.serviceId;
            actualEvent.event_id = event.eventId;
            tsDescriptor.actual_events.push_back(actualEvent);
        }

        for (const auto& otherNetworkEvent : mmtDescriptor.otherNetworkEvents) {
            ts::EventGroupDescriptor::OtherEvent otherEvent;
            otherEvent.original_network_id = otherNetworkEvent.originalNetworkId;
            otherEvent.transport_stream_id = otherNetworkEvent.tlvStreamId;
            otherEvent.service_id = otherNetworkEvent.serviceId;
            otherEvent.event_id = otherNetworkEvent.eventId;
            tsDescriptor.other_events.push_back(otherEvent);
        }

        tsDescriptor.private_data.resize(mmtDescriptor.privateDataByte.size());
        if (mmtDescriptor.privateDataByte.size()) {
            memcpy(tsDescriptor.private_data.data(), mmtDescriptor.privateDataByte.data(), mmtDescriptor.privateDataByte.size());
        }
        return tsDescriptor;
    }
};

template <>
struct DescriptorConverter<MmtTlv::MhParentalRatingDescriptor> {
    static ts::ParentalRatingDescriptor convert(const MmtTlv::MhParentalRatingDescriptor& mmtDescriptor) {
        ts::ParentalRatingDescriptor tsDescriptor;

        for (const auto& entry : mmtDescriptor.entries) {
            ts::UString countryCode = ts::UString::FromUTF8(entry.countryCode);
            ts::ParentalRatingDescriptor::Entry tsEntry(countryCode, entry.rating);
            tsDescriptor.entries.push_back(tsEntry);
        }

        return tsDescriptor;
    }
};

template <>
struct DescriptorConverter<MmtTlv::MhSeriesDescriptor> {
    static ts::SeriesDescriptor convert(const MmtTlv::MhSeriesDescriptor& mmtDescriptor) {
        ts::SeriesDescriptor tsDescriptor;
        tsDescriptor.series_id = mmtDescriptor.seriesId;
        tsDescriptor.repeat_label = mmtDescriptor.repeatLabel;
        tsDescriptor.program_pattern = mmtDescriptor.programPattern;

        if (mmtDescriptor.expireDateValidFlag) {
            struct tm tm;
            EITDecodeMjd(mmtDescriptor.expireDate, &tm.tm_year, &tm.tm_mon, &tm.tm_mday);

            try {
                tsDescriptor.expire_date = ts::Time(tm.tm_year, tm.tm_mon, tm.tm_mday, 0, 0);
            }
            catch (const ts::Time::TimeError&) {
                tsDescriptor.expire_date.reset();
            }
        }

        tsDescriptor.episode_number = mmtDescriptor.episodeNumber;
        tsDescriptor.last_episode_number = mmtDescriptor.lastEpisodeNumber;
        tsDescriptor.series_name = toAribDescriptorText(mmtDescriptor.seriesNameChar);

        return tsDescriptor;
    }
};


template <>
struct DescriptorConverter<MmtTlv::ContentCopyControlDescriptor> {
    static ts::DigitalCopyControlDescriptor convert(const MmtTlv::ContentCopyControlDescriptor& mmtDescriptor) {
        ts::DigitalCopyControlDescriptor tsDescriptor;
        tsDescriptor.digital_recording_control_data = mmtDescriptor.digitalRecordingControlData;

        if (mmtDescriptor.maximumBitrateFlag) {
            tsDescriptor.maximum_bitrate = mmtDescriptor.maximumBitrate;
        }

        for (const auto& component : mmtDescriptor.components) {
            ts::DigitalCopyControlDescriptor::Component tsComponent;
            tsComponent.component_tag = static_cast<uint8_t>(component.componentTag);
            tsComponent.digital_recording_control_data = component.digitalRecordingControlData;
            if (component.maximumBitrateFlag) {
                tsComponent.maximum_bitrate = component.maximumBitrate;
            }
            tsDescriptor.components.push_back(tsComponent);
        }

        return tsDescriptor;
    }
};

template <>
struct DescriptorConverter<MmtTlv::MultimediaServiceInformationDescriptor> {
    static ts::DataContentDescriptor convert(const MmtTlv::MultimediaServiceInformationDescriptor& mmtDescriptor) {
        ts::DataContentDescriptor tsDescriptor;
        tsDescriptor.data_component_id = mmtDescriptor.dataComponentId;

        if (mmtDescriptor.dataComponentId == 0x0020) {
            tsDescriptor.ISO_639_language_code = ts::UString::FromUTF8(mmtDescriptor.language);

            tsDescriptor.text = toAribDescriptorText(mmtDescriptor.text);
        }

        tsDescriptor.selector_bytes.resize(mmtDescriptor.selectorByte.size());
        if (mmtDescriptor.selectorByte.size()) {
            memcpy(tsDescriptor.selector_bytes.data(), mmtDescriptor.selectorByte.data(), mmtDescriptor.selectorByte.size());
        }

        return tsDescriptor;
    }
};

template <>
struct DescriptorConverter<MmtTlv::MhServiceDescriptor> {
    static std::optional<std::vector<uint8_t>> convert(const MmtTlv::MhServiceDescriptor& mmtDescriptor) {
        std::string serviceProviderName = arib::text::encode(mmtDescriptor.serviceProviderName);
        std::string serviceName = arib::text::encode(mmtDescriptor.serviceName);

        size_t descriptorLength = 1 // service_type
            + 1 // service_provider_name_length
            + serviceProviderName.size() // service_provider_name
            + 1 // service_name_length
            + serviceName.size(); // service_name

        if (descriptorLength > 255) {
            return std::nullopt;
        }

        if (serviceProviderName.size() > 255 || serviceName.size() > 255) {
            return std::nullopt;
        }

        MmtTlv::Common::WriteStream s;
        s.put8U(0x48); // descriptor_tag
        s.put8U(static_cast<uint8_t>(descriptorLength)); // descriptor_length
        s.put8U(mmtDescriptor.serviceType); // service_type
        s.put8U(static_cast<uint8_t>(serviceProviderName.size())); // service_provider_name_length
        if (serviceProviderName.size()) {
            s.write(serviceProviderName); // service_provider_name
        }
        s.put8U(static_cast<uint8_t>(serviceName.size())); // service_name_length
        if (serviceName.size()) {
            s.write(serviceName); // service_name
        }

        return s.getData();
    }
};

template <>
struct DescriptorConverter<MmtTlv::MhLogoTransmissionDescriptor> {
    static ts::LogoTransmissionDescriptor convert(const MmtTlv::MhLogoTransmissionDescriptor& mmtDescriptor) {
        ts::LogoTransmissionDescriptor tsDescriptor;
        tsDescriptor.logo_transmission_type = mmtDescriptor.logoTransmissionType;
        if (mmtDescriptor.logoTransmissionType == 0x01) {
            tsDescriptor.logo_id = mmtDescriptor.logoId;
            tsDescriptor.logo_version = mmtDescriptor.logoVersion;
            tsDescriptor.download_data_id = mmtDescriptor.downloadDataId;
        }
        else if (mmtDescriptor.logoTransmissionType == 0x02) {
            tsDescriptor.logo_id = mmtDescriptor.logoId;
        }
        else if (mmtDescriptor.logoTransmissionType == 0x03) {
            tsDescriptor.logo_char = toAribDescriptorText(mmtDescriptor.logoChar);
        }
        return tsDescriptor;
    }
};

template <>
struct DescriptorConverter<MmtTlv::MhStreamIdentificationDescriptor> {
    static ts::StreamIdentifierDescriptor convert(const MmtTlv::MhStreamIdentificationDescriptor& mmtDescriptor) {
        ts::StreamIdentifierDescriptor tsDescriptor(static_cast<uint8_t>(mmtDescriptor.componentTag));
        return tsDescriptor;
    }
};

template <>
struct DescriptorConverter<MmtTlv::AccessControlDescriptor> {
    static ts::ISDBAccessControlDescriptor convert(const MmtTlv::AccessControlDescriptor& mmtDescriptor) {
        ts::ISDBAccessControlDescriptor tsDescriptor;
        tsDescriptor.CA_system_id = mmtDescriptor.caSystemId;
        tsDescriptor.pid = 0x200; // Not implemented

        tsDescriptor.private_data.resize(mmtDescriptor.privateData.size());
        if (mmtDescriptor.privateData.size()) {
            memcpy(tsDescriptor.private_data.data(), mmtDescriptor.privateData.data(), mmtDescriptor.privateData.size());
        }

        return tsDescriptor;
    }
};

template <>
struct DescriptorConverter<MmtTlv::NetworkNameDescriptor> {
    static std::optional<std::vector<uint8_t>> convert(const MmtTlv::NetworkNameDescriptor& mmtDescriptor) {
        std::string networkName = arib::text::encode(mmtDescriptor.networkName);
        size_t descriptorLength = networkName.size();

        if (descriptorLength > 255) {
            return std::nullopt;
        }

        MmtTlv::Common::WriteStream s;
        s.put8U(0x40); // descriptor_tag
        s.put8U(static_cast<uint8_t>(descriptorLength)); // descriptor_length
        if (networkName.size()) {
            s.write(networkName);
        }

        return s.getData();
    }
};

template <>
struct DescriptorConverter<MmtTlv::ServiceListDescriptor> {
    static ts::ServiceListDescriptor convert(const MmtTlv::ServiceListDescriptor& mmtDescriptor) {
        ts::ServiceListDescriptor tsDescriptor;
        for (auto const& service : mmtDescriptor.services) {
            tsDescriptor.addService(service.serviceId, service.serviceType);
        }
        return tsDescriptor;
    }
};
