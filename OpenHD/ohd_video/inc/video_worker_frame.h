#pragma once

#include <algorithm>
#include <functional>

#include "openhd_video_frame.h"
#include "video_worker_ipc.h"

namespace openhd::video_worker {
inline bool send_frame(int fd, uint32_t sequence,
                       const FragmentedVideoFrame& frame) {
  Header header{Type::FrameBegin, sequence};
  header.flags = (frame.enable_ultra_secure_encryption ? 1u : 0u) |
                 (frame.is_intra_stream ? 2u : 0u) |
                 (frame.is_idr_frame ? 4u : 0u) |
                 (frame.is_subframe_batch ? 8u : 0u);
  header.created_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                          frame.creation_time.time_since_epoch())
                          .count();
  const auto encoded_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                              frame.first_encoded_output.time_since_epoch()).count();
  if (!send_packet(fd, header, encoded_ns ? &encoded_ns : nullptr,
                   encoded_ns ? sizeof(encoded_ns) : 0)) return false;
  // Each Unix socket message has its own kernel buffer overhead. Batch RTP
  // fragments so a large keyframe can fit in the bounded worker socket.
  std::array<uint8_t, kChunkSize> batch;
  std::size_t batch_size = 0;
  const Header batch_header{Type::FragmentBatch, sequence};
  for (const auto& fragment : frame.rtp_fragments) {
    if (!fragment || fragment->empty() ||
        fragment->size() > kChunkSize - sizeof(uint16_t))
      return false;
    const auto size = static_cast<uint16_t>(fragment->size());
    if (batch_size + sizeof(size) + size > batch.size()) {
      if (!send_packet(fd, batch_header, batch.data(), batch_size)) return false;
      batch_size = 0;
    }
    std::memcpy(batch.data() + batch_size, &size, sizeof(size));
    batch_size += sizeof(size);
    std::memcpy(batch.data() + batch_size, fragment->data(), size);
    batch_size += size;
  }
  if (batch_size && !send_packet(fd, batch_header, batch.data(), batch_size))
    return false;
  if (frame.dirty_frame) {
    for (std::size_t offset = 0; offset < frame.dirty_frame->size();
         offset += kChunkSize) {
      auto size = std::min(kChunkSize, frame.dirty_frame->size() - offset);
      if (!send_packet(fd, {Type::Raw, sequence},
                       frame.dirty_frame->data() + offset, size))
        return false;
    }
  }
  // A congested socket drops the in-progress batch. The next FrameBegin
  // discards any partial IPC assembly; earlier RTP batches remain valid.
  return send_packet(fd, {Type::FrameEnd, sequence});
}

class FrameAssembler {
 public:
  bool accept(const Header& header, const std::vector<uint8_t>& data) {
    if (header.type == Type::FrameBegin) {
      frame = {};
      m_bytes = 0;
      m_active = true;
      m_sequence = header.sequence;
      frame.creation_time = std::chrono::steady_clock::time_point(
          std::chrono::duration_cast<std::chrono::steady_clock::duration>(
              std::chrono::nanoseconds(header.created_ns)));
      if (data.size() == sizeof(int64_t)) {
        int64_t encoded_ns;
        std::memcpy(&encoded_ns, data.data(), sizeof(encoded_ns));
        frame.first_encoded_output = std::chrono::steady_clock::time_point(
            std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                std::chrono::nanoseconds(encoded_ns)));
      }
      frame.enable_ultra_secure_encryption = header.flags & 1;
      frame.is_intra_stream = header.flags & 2;
      frame.is_idr_frame = header.flags & 4;
      frame.is_subframe_batch = header.flags & 8;
      return false;
    }
    if (!m_active || header.sequence != m_sequence) return false;
    if (header.type == Type::FrameEnd) {
      m_active = false;
      return m_bytes != 0;
    }
    if (header.type != Type::Raw && header.type != Type::FragmentBatch)
      return false;
    if (header.type == Type::Raw) m_bytes += data.size();
    if (m_bytes > kMaxFrameSize ||
        (header.type == Type::FragmentBatch && !append_fragments(data))) {
      m_active = false;
      frame = {};
      return false;
    }
    if (header.type == Type::Raw) {
      if (!frame.dirty_frame)
        frame.dirty_frame = std::make_shared<std::vector<uint8_t>>();
      frame.dirty_frame->insert(frame.dirty_frame->end(), data.begin(),
                                data.end());
    }
    return false;
  }
  FragmentedVideoFrame frame;

 private:
  bool append_fragments(const std::vector<uint8_t>& batch) {
    std::size_t offset = 0;
    while (offset < batch.size()) {
      uint16_t size;
      if (batch.size() - offset < sizeof(size)) return false;
      std::memcpy(&size, batch.data() + offset, sizeof(size));
      offset += sizeof(size);
      if (size == 0 || size > batch.size() - offset ||
          frame.rtp_fragments.size() >= 4096 || size > kMaxFrameSize - m_bytes)
        return false;
      frame.rtp_fragments.push_back(std::make_shared<std::vector<uint8_t>>(
          batch.begin() + offset, batch.begin() + offset + size));
      m_bytes += size;
      offset += size;
    }
    return true;
  }

  bool m_active = false;
  uint32_t m_sequence = 0;
  std::size_t m_bytes = 0;
};
}  // namespace openhd::video_worker
