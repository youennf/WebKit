/*
 * Copyright (C) 2026 Apple Inc. All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY APPLE INC. AND ITS CONTRIBUTORS ``AS IS''
 * AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO,
 * THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 * PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL APPLE INC. OR ITS CONTRIBUTORS
 * BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF
 * THE POSSIBILITY OF SUCH DAMAGE.
 */

#include "config.h"
#include "AnnexBUtilities.h"

#include <array>
#include <wtf/FlipBytes.h>
#include <wtf/StdLibExtras.h>

namespace WebCore {

Vector<NaluIndex> findNaluIndices(std::span<const uint8_t> buffer)
{
    // This is sorta like Boyer-Moore, but with only the first optimization step: given a 3-byte
    // sequence we're looking at, if the 3rd byte isn't 1 or 0, skip ahead to the next 3-byte
    // sequence. 0s and 1s are relatively rare, so this will skip the majority of reads/checks.
    constexpr size_t naluShortStartSequenceSize = 3;
    Vector<NaluIndex> indices;
    if (buffer.size() < naluShortStartSequenceSize)
        return indices;

    size_t end = buffer.size() - naluShortStartSequenceSize;
    for (size_t i = 0; i < end;) {
        if (buffer[i + 2] > 1) {
            i += 3;
            continue;
        }
        if (buffer[i + 2] == 1) {
            if (!buffer[i + 1] && !buffer[i]) {
                NaluIndex index { i, i + 3, 0 };
                if (index.startOffset > 0 && !buffer[index.startOffset - 1])
                    --index.startOffset;

                if (!indices.isEmpty())
                    indices.last().payloadSize = index.startOffset - indices.last().payloadStartOffset;

                indices.append(index);
            }
            i += 3;
        } else
            ++i;
    }

    if (!indices.isEmpty())
        indices.last().payloadSize = buffer.size() - indices.last().payloadStartOffset;

    return indices;
}

Vector<uint8_t> parseRbsp(std::span<const uint8_t> data)
{
    Vector<uint8_t> out(ReserveCapacityTag { }, data.size());
    for (size_t i = 0; i < data.size();) {
        if (data.size() - i >= 3 && !data[i] && !data[i + 1] && data[i + 2] == 3) {
            out.append(data[i++]);
            out.append(data[i++]);
            // Skip the emulation prevention byte.
            i++;
        } else
            out.append(data[i++]);
    }
    return out;
}

Vector<uint8_t> annexBToLengthPrefixed(std::span<const uint8_t> data, std::span<const NaluIndex> naluIndices)
{
    size_t totalSize = 0;
    for (auto& index : naluIndices) {
        if (index.payloadSize)
            totalSize += sizeof(uint32_t) + index.payloadSize;
    }

    Vector<uint8_t> result(ReserveCapacityTag { }, totalSize);
    for (auto& index : naluIndices) {
        if (!index.payloadSize)
            continue;
        uint32_t length = flipBytes(static_cast<uint32_t>(index.payloadSize));
        result.append(asByteSpan(length));
        result.append(data.subspan(index.payloadStartOffset, index.payloadSize));
    }

    return result;
}

static constexpr std::array<uint8_t, 4> annexBStartCode { 0, 0, 0, 1 };
static constexpr uint8_t supportedLengthSizeMinusOne = 3;

namespace {

class ConfigurationRecordReader {
public:
    explicit ConfigurationRecordReader(std::span<const uint8_t> data)
        : m_data(data)
    {
    }

    std::optional<uint8_t> readByte()
    {
        if (m_data.empty())
            return { };
        return consume(m_data);
    }

    std::optional<uint16_t> readUInt16()
    {
        if (m_data.size() < 2)
            return { };
        uint16_t value = m_data[0] << 8 | m_data[1];
        skip(m_data, 2);
        return value;
    }

    bool skipBytes(size_t size)
    {
        if (m_data.size() < size)
            return false;
        skip(m_data, size);
        return true;
    }

    // Reads a 16 bit size followed by a NALU, and appends it with an Annex B start code.
    bool appendNalu(Vector<uint8_t>& result)
    {
        auto size = readUInt16();
        if (!size || m_data.size() < *size)
            return false;
        result.append(std::span { annexBStartCode });
        result.append(consumeSpan(m_data, *size));
        return true;
    }

private:
    std::span<const uint8_t> m_data;
};

}

std::optional<Vector<uint8_t>> annexBParameterSetsFromAVCDecoderConfigurationRecord(std::span<const uint8_t> record)
{
    // ISO/IEC 14496-15, 5.3.3.1.2.
    ConfigurationRecordReader reader { record };
    if (!reader.skipBytes(4))
        return { };

    auto lengthSizeMinusOne = reader.readByte();
    if (!lengthSizeMinusOne || (*lengthSizeMinusOne & 0x3) != supportedLengthSizeMinusOne)
        return { };

    Vector<uint8_t> result;
    auto numOfSequenceParameterSets = reader.readByte();
    if (!numOfSequenceParameterSets)
        return { };
    for (uint8_t i = 0; i < (*numOfSequenceParameterSets & 0x1F); ++i) {
        if (!reader.appendNalu(result))
            return { };
    }

    auto numOfPictureParameterSets = reader.readByte();
    if (!numOfPictureParameterSets)
        return { };
    for (uint8_t i = 0; i < *numOfPictureParameterSets; ++i) {
        if (!reader.appendNalu(result))
            return { };
    }

    return result;
}

std::optional<Vector<uint8_t>> annexBParameterSetsFromHEVCDecoderConfigurationRecord(std::span<const uint8_t> record)
{
    // ISO/IEC 14496-15, 8.3.3.1.2.
    ConfigurationRecordReader reader { record };
    if (!reader.skipBytes(21))
        return { };

    auto lengthSizeMinusOne = reader.readByte();
    if (!lengthSizeMinusOne || (*lengthSizeMinusOne & 0x3) != supportedLengthSizeMinusOne)
        return { };

    auto numOfArrays = reader.readByte();
    if (!numOfArrays)
        return { };

    Vector<uint8_t> result;
    for (uint8_t i = 0; i < *numOfArrays; ++i) {
        // array_completeness, reserved and NAL_unit_type.
        if (!reader.skipBytes(1))
            return { };
        auto numNalus = reader.readUInt16();
        if (!numNalus)
            return { };
        for (uint16_t j = 0; j < *numNalus; ++j) {
            if (!reader.appendNalu(result))
                return { };
        }
    }

    return result;
}

std::optional<Vector<uint8_t>> lengthPrefixedToAnnexB(std::span<const uint8_t> data, std::span<const uint8_t> annexBPrefix)
{
    Vector<uint8_t> result(ReserveCapacityTag { }, annexBPrefix.size() + data.size());
    result.append(annexBPrefix);

    while (!data.empty()) {
        if (data.size() < sizeof(uint32_t))
            return { };
        uint32_t naluSize = data[0] << 24 | data[1] << 16 | data[2] << 8 | data[3];
        skip(data, sizeof(uint32_t));
        if (naluSize > data.size())
            return { };
        result.append(std::span { annexBStartCode });
        result.append(consumeSpan(data, naluSize));
    }

    return result;
}

}
