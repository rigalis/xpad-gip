#include <libusb-1.0/libusb.h>
#include <fmt/core.h>
#include <cstdio>
#include <cstring>
#include <vector>
#include <chrono>
#include <thread>
#include <cassert>
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
#include <openssl/sha.h>
#include <openssl/evp.h>
#include <openssl/rsa.h>
#include <openssl/pem.h>
#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/hmac.h>
#pragma GCC diagnostic pop

constexpr uint16_t VID = 0x03f0, PID = 0x07a0;
constexpr uint8_t EP_OUT = 0x01, EP_IN = 0x81;
constexpr int TIMEOUT = 2000;
constexpr uint32_t GIP_MTU = 58;

// --- LEB128 encoding/decoding ---
std::vector<uint8_t> enc_leb128(uint32_t v) {
    std::vector<uint8_t> r;
    do { r.push_back((v & 0x7f) | (v > 0x7f ? 0x80 : 0)); v >>= 7; } while (v);
    return r;
}

struct Leb128Result { uint32_t val; int bytes; };
Leb128Result dec_leb128(const uint8_t* buf, int max) {
    uint32_t v = 0; int shift = 0, i = 0;
    while (i < max && i < 5) {
        v |= (buf[i] & 0x7f) << shift;
        if (!(buf[i++] & 0x80)) break;
        shift += 7;
    }
    return {v, i};
}

// --- Crypto helpers ---
static std::vector<uint8_t> sha2(const uint8_t* d, size_t n) {
    std::vector<uint8_t> h(SHA256_DIGEST_LENGTH);
    SHA256(d, n, h.data());
    return h;
}

static std::vector<uint8_t> hmac2(const uint8_t* key, int klen, const uint8_t* d, int dlen) {
    std::vector<uint8_t> out(EVP_MAX_MD_SIZE);
    unsigned int olen = 0;
    HMAC(EVP_sha256(), key, klen, d, dlen, out.data(), &olen);
    out.resize(olen);
    return out;
}

static std::vector<uint8_t> prf2(const uint8_t* secret, int secret_len,
                                   const char* label,
                                   const uint8_t* seed, int seed_len,
                                   int out_len) {
    std::vector<uint8_t> ls;
    ls.insert(ls.end(), label, label + strlen(label));
    ls.insert(ls.end(), seed, seed + seed_len);
    auto a = hmac2(secret, secret_len, ls.data(), ls.size());
    std::vector<uint8_t> out;
    while ((int)out.size() < out_len) {
        std::vector<uint8_t> ain{a.begin(), a.end()};
        ain.insert(ain.end(), ls.begin(), ls.end());
        auto block = hmac2(secret, secret_len, ain.data(), ain.size());
        out.insert(out.end(), block.begin(), block.end());
        a = hmac2(secret, secret_len, a.data(), a.size());
    }
    out.resize(out_len);
    return out;
}

static void unbind_xone() {
    // Unbind xone from both interfaces if bound
    for (const char* iface : {"1-1:1.0", "1-1:1.1"}) {
        FILE* f = fopen("/sys/bus/usb/drivers/xone-wired/unbind", "w");
        if (f) { fprintf(f, "%s", iface); fclose(f); }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
}

// ==================== Probe ====================
struct Probe {
    libusb_device_handle* h;
    libusb_context* ctx_;
    uint8_t seq = 1;          // host→controller seq counter
    uint8_t ack_seq = 0x10;   // starting seq for ACK packets (xone uses 0x10+)

    uint8_t host_random[32]{};
    uint8_t client_random[32]{};
    std::vector<uint8_t> master_secret;
    std::vector<uint8_t> transcript;
    std::vector<uint8_t> rx_buf; // bytes accumulated by async read callback

    // Async read: always-submitted URB so no gap between write and read
    libusb_transfer* async_tr_ = nullptr;
    uint8_t async_buf_[64];
    bool async_stop_ = false;

    static void LIBUSB_CALL async_read_cb(libusb_transfer* tr) {
        Probe* p = (Probe*)tr->user_data;
        if (tr->actual_length > 0) {
            fprintf(stderr, "  [RX %db:", tr->actual_length);
            for (int i = 0; i < tr->actual_length; i++)
                fprintf(stderr, " %02x", tr->buffer[i]);
            fprintf(stderr, "]\n");
            p->rx_buf.insert(p->rx_buf.end(), tr->buffer, tr->buffer + tr->actual_length);
        }
        if (!p->async_stop_ &&
            (tr->status == LIBUSB_TRANSFER_COMPLETED || tr->status == LIBUSB_TRANSFER_TIMED_OUT)) {
            // Re-arm immediately — zero gap between reads
            libusb_fill_interrupt_transfer(tr, p->h, EP_IN, p->async_buf_, 64, async_read_cb, p, 0);
            libusb_submit_transfer(tr);
        } else {
            // Stop requested, error, or cancelled — clean up transfer
            if (p->async_tr_ == tr) p->async_tr_ = nullptr;
            libusb_free_transfer(tr);
        }
    }

    void start_async_read() {
        if (async_tr_) return;
        async_stop_ = false;
        async_tr_ = libusb_alloc_transfer(0);
        libusb_fill_interrupt_transfer(async_tr_, h, EP_IN, async_buf_, 64, async_read_cb, this, 0);
        libusb_submit_transfer(async_tr_);
    }

    void stop_async_read() {
        if (!async_tr_) return;
        async_stop_ = true;
        libusb_cancel_transfer(async_tr_);
        // Handle events until callback frees the transfer
        struct timeval tv = {0, 50000};
        while (async_tr_)
            libusb_handle_events_timeout(ctx_, &tv);
    }

    Probe(libusb_device_handle* h, libusb_context* ctx) : h(h), ctx_(ctx) {
        start_async_read();
    }

    ~Probe() {
        stop_async_read();
    }

    static int leb128_size(uint32_t v) {
        int n = 0;
        do { n++; v >>= 7; } while (v);
        return n;
    }

    // Build GIP header matching xone's gip_encode_header scheme.
    // Padding goes BETWEEN the length varint and chunk_offset varint
    // (extending the length varint by one byte) when the total
    // header length including both varints would be odd.
    std::vector<uint8_t> gip_hdr(uint8_t cmd, uint8_t opts, uint32_t payload_len,
                                   bool chunked, uint32_t chunk_offset, uint8_t useq) {
        std::vector<uint8_t> h = {cmd, opts, useq};
        auto len_l = enc_leb128(payload_len);
        h.insert(h.end(), len_l.begin(), len_l.end());
        if (chunked) {
            int len_bytes = leb128_size(payload_len);
            int off_bytes = leb128_size(chunk_offset);
            if ((3 + len_bytes + off_bytes) % 2) {
                h.back() |= 0x80;
                h.push_back(0x00);
            }
            auto off_l = enc_leb128(chunk_offset);
            h.insert(h.end(), off_l.begin(), off_l.end());
        } else {
            if (h.size() % 2) h.push_back(0x00);
        }
        return h;
    }
    // Build GIP header using this->seq
    std::vector<uint8_t> gip_hdr(uint8_t cmd, uint8_t opts, uint32_t payload_len,
                                   bool chunked, uint32_t chunk_offset) {
        return gip_hdr(cmd, opts, payload_len, chunked, chunk_offset, seq);
    }

    // Low-level raw send
    void send_raw(const std::vector<uint8_t>& hdr, const std::vector<uint8_t>& payload) {
        std::vector<uint8_t> pkt(hdr);
        pkt.insert(pkt.end(), payload.begin(), payload.end());
        int t = 0;
        int r = libusb_interrupt_transfer(h, EP_OUT, pkt.data(), pkt.size(), &t, TIMEOUT);
        if (r != 0) fmt::println("  send_raw error: {} t={}", r, t);
        if (r == 0) {
            fmt::print("  SEND {:3d}b:", pkt.size());
            for (auto b : pkt) fmt::print(" {:02x}", b);
            fmt::println("");
        }
    }

    // Simple GIP send (no chunking)
    void send_gip(uint8_t cmd, uint8_t opts, const std::vector<uint8_t>& payload) {
        auto hdr = gip_hdr(cmd, opts, payload.size(), false, 0);
        send_raw(hdr, payload);
        seq++;
    }

    // Chunked GIP send: matches xone's gip_send_pkt + gip_send_remaining_chunks flow.
    // Phase 1: first chunk with ACK|CHUNK_START|CHUNK, chunk_offset=total.
    // Phase 2: wait for controller's GIP ACK (cmd=0x01) for first chunk.
    // Phase 3: remaining chunks with INCREMENTING seq, ACK only on last data.
    // Phase 4: wait for last-chunk GIP ACK (xone handles this in gip_handle_pkt_acknowledge).
    // Phase 5: empty completion (length=0, offset=total).
    void send_gip_chunked(uint8_t cmd, uint8_t opts, const std::vector<uint8_t>& payload) {
        if (payload.size() <= GIP_MTU) {
            send_gip(cmd, opts, payload);
            return;
        }
        uint32_t total = payload.size();

        // Forearm function: wait for GIP ACK (cmd=0x01) with specific seq
        auto wait_gip_ack = [&](uint8_t expect_seq, const char* phase_label) -> bool {
            fmt::println("    {}: waiting for GIP ACK seq={:02x}...", phase_label, expect_seq);
            auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
            while (std::chrono::steady_clock::now() < deadline) {
                auto resp = read_one(100);
                if (resp.cmd == 0x01) {
                    if (resp.rseq == expect_seq) {
                        fmt::println("      -> GIP ACK seq={:02x} ✓", resp.rseq);
                        return true;
                    }
                    fmt::println("      -> GIP ACK seq={:02x} (not ours)", resp.rseq);
                    continue;
                }
                if (resp.cmd == 0x02) {
                    fmt::println("      -> ANNOUNCE, IDENTIFY");
                    send_gip(0x04, 0x20, {});
                    continue;
                }
                if (resp.cmd == 0x06) {
                    fmt::println("      -> AUTH during wait, forwarding ACK");
                    send_ack(resp.rseq, resp.cmd, 0, resp.payload.size(), resp.payload.size());
                    continue;
                }
                // cmd=0 is timeout, keep trying
            }
            fmt::println("    {}: timeout!", phase_label);
            return false;
        };

        // Phase 1: first chunk with ACK + CHUNK_START + CHUNK
        uint8_t first_seq = seq;
        uint32_t first_chunk = std::min(total, (uint32_t)GIP_MTU);
        uint8_t chopts = opts | 0x10 | 0x40 | 0x80;
        send_raw(gip_hdr(cmd, chopts, first_chunk, true, total, first_seq), {payload.data(), payload.data() + first_chunk});
        seq++;
        fmt::println("    chunk phase1: first_chunk={} total={} seq={:02x}", first_chunk, total, first_seq);

        // Phase 2: wait for first-chunk ACK
        if (!wait_gip_ack(first_seq, "phase2"))
            return;

        // Phase 3: remaining chunks with SAME seq (xone reuses header seq).
        // xone gip_init_chunk_buffer clears ACK|CHUNK_START from saved header (opts=0xA0),
        // then gip_send_remaining_chunks adds ACK only on last data chunk (0xB0).
        uint32_t offset = first_chunk;
        while (offset < total) {
            uint32_t chunk = std::min(total - offset, GIP_MTU);
            bool last_overall = (offset + chunk >= total);
            chopts = (opts & ~0x10) | 0x80; // INTERNAL | CHUNK (0xA0), no ACK
            if (last_overall) chopts |= 0x10; // +ACK for last data (0xB0)
            send_raw(gip_hdr(cmd, chopts, chunk, true, offset, first_seq),
                     {payload.data() + offset, payload.data() + offset + chunk});
            offset += chunk;
        }

        // Phase 4: wait for last-data-chunk ACK (xone gip_handle_pkt_acknowledge
        // sends the completion only after controller ACKs the last batch)
        // last data chunk has opts=B0 which includes ACK flag
        if (!wait_gip_ack(first_seq, "phase4"))
            return;

        // Phase 5: empty completion (xone gip_handle_pkt_acknowledge:
        // hdr.packet_length=0, hdr.chunk_offset=buf->length)
        send_raw(gip_hdr(cmd, (opts & ~0x10) | 0x80, 0, true, total, first_seq), {});
        seq++;
    }

    // Read and discard ACK responses
    void ack_loop(int max) {
        for (int i = 0; i < max; i++) {
            uint8_t buf[64] = {}; int t = 0;
            int r = libusb_interrupt_transfer(h, EP_IN, buf, 64, &t, 100);
            if (r != 0 || t <= 0) break;
            if (buf[0] == 0x01) continue; // GIP ACK, discard
            // Non-ACK packet — we don't expect this here, so continue
            continue;
        }
    }

    // Send GIP ACK (xone gip_pkt_acknowledge format)
    // Payload: [00] [resp_cmd] [0x20] [u16 LE total_received] [00 00] [u16 LE remaining]
    //   total_received = data_offset + pkt_length (cumulative bytes received for this response)
    //   remaining = total_size - total_received (0 for non-chunked / last-chunk / completion)
    void send_ack(uint8_t rseq, uint8_t resp_cmd, uint32_t data_offset,
                  uint32_t pkt_length, uint32_t total_size) {
        uint16_t total = data_offset + pkt_length;
        uint16_t remaining = (total_size > total) ? (uint16_t)(total_size - total) : 0;

        std::vector<uint8_t> payload = {0x00, resp_cmd, 0x20};
        payload.push_back(total & 0xff);
        payload.push_back((total >> 8) & 0xff);
        payload.push_back(0x00);
        payload.push_back(0x00);
        payload.push_back(remaining & 0xff);
        payload.push_back((remaining >> 8) & 0xff);

        // Per xone protocol.c: gip_acknowledge_pkt:
        //   hdr.sequence = ack->sequence (response seq, not host seq)
        //   hdr.options = client->id | GIP_OPT_INTERNAL (0x00 | 0x20 = 0x20)
        auto save_seq = seq;
        seq = rseq;
        auto hdr = gip_hdr(0x01, 0x20, 9, false, 0);
        seq = save_seq;
        send_raw(hdr, payload);
    }

    // === Auth helpers ===

    // Build and send AUTH send-pkt (matches xone's gip_auth_send_pkt).
    // Structure: handshake_hdr(6) + data_hdr(4) + data(N) + trailer(8)
    //   handshake_hdr.len = 4 + N (data_hdr + data)
    //   data_hdr = {auth_cmd, version, big_endian_u16(N)}
    // Transcript: pkt+6, handshake_hdr.len bytes (data_hdr + data, excludes handshake_hdr and trailer)
    std::vector<uint8_t> auth_send(uint8_t auth_cmd, const std::vector<uint8_t>& data) {
        uint16_t data_len = 4 + data.size(); // data_hdr(4) + raw data

        std::vector<uint8_t> pkt;
        pkt.push_back(0x00); pkt.push_back(0x41); pkt.push_back(0x00); pkt.push_back(auth_cmd);
        pkt.push_back((data_len >> 8) & 0xff); pkt.push_back(data_len & 0xff);
        // data_hdr (mandatory, part of transcript)
        pkt.push_back(auth_cmd);
        pkt.push_back(0x01); // auth v1 version
        pkt.push_back((data.size() >> 8) & 0xff);
        pkt.push_back(data.size() & 0xff);
        // raw data
        pkt.insert(pkt.end(), data.begin(), data.end());
        // trailer (8)
        pkt.insert(pkt.end(), 8, 0);

        // Transcript: handshake_hdr.len bytes starting after handshake_hdr(6) = data_hdr(4)+data
        transcript.insert(transcript.end(), pkt.begin() + 6, pkt.begin() + 6 + data_len);

        send_gip_chunked(0x06, 0x30, pkt);
        return pkt;
    }

    // Build and send AUTH request-pkt (handshake_hdr + trailer, no data_hdr/data)
    // handshake_hdr.len = 4 + expected_len (expected response data_hdr + payload)
    void auth_request(uint8_t auth_cmd, uint16_t expected_len) {
        uint16_t data_len = 4 + expected_len; // expected data_hdr + payload
        std::vector<uint8_t> pkt(14, 0); // handshake_hdr(6) + trailer(8)
        pkt[0] = 0x00; pkt[1] = 0x42; pkt[3] = auth_cmd;
        pkt[4] = (data_len >> 8) & 0xff; pkt[5] = data_len & 0xff;

        send_gip_chunked(0x06, 0x30, pkt);
    }

    // === Response reading ===

    // Read one response from controller.
    // Decodes GIP header, optionally sends ACK.
    // Returns: {cmd, opts, seq, payload_vec, chunk_offset} or empty vector on timeout
    struct Resp {
        uint8_t cmd, opts, rseq;
        std::vector<uint8_t> payload;
        uint32_t chunk_offset;
        bool is_chunked;
    };

    // Parse one GIP packet from raw buffer starting at offset `off`.
    // Returns {parsed_offset, Resp} or {pos, null} if incomplete.
    struct ParseResult { int consumed; Resp resp; bool complete; };
    ParseResult parse_one(const uint8_t* buf, int len) {
        Resp r{};
        if (len < 3) return {0, r, false};
        r.cmd = buf[0];
        r.opts = buf[1];
        r.rseq = buf[2];

        int pos = 3;
        if (pos >= len) return {0, r, false};
        auto [plen, lbytes] = dec_leb128(buf + pos, len - pos);
        if (lbytes == 0) return {0, r, false};
        pos += lbytes;

        r.is_chunked = (r.opts & 0x80);
        r.chunk_offset = 0;
        if (r.is_chunked) {
            if (pos >= len) return {0, r, false};
            auto [coff, cbytes] = dec_leb128(buf + pos, len - pos);
            if (cbytes == 0) return {0, r, false};
            r.chunk_offset = coff;
            pos += cbytes;
        }

        uint32_t avail = (len - pos);
        uint32_t copy = std::min(plen, avail);
        r.payload.assign(buf + pos, buf + pos + copy);
        int total = pos + copy;
        // Even-byte padding consumed
        if (total < len && (total % 2)) total++;
        return {total, r, true};
    }

    // Read one GIP packet using the always-pending async read.
    // rx_buf is populated by the async callback; we drain it here.
    Resp read_one(int timeout_ms = 300) {
        // Parse from existing buffer first
        if (!rx_buf.empty()) {
            auto p = parse_one(rx_buf.data(), rx_buf.size());
            if (p.complete) {
                rx_buf.erase(rx_buf.begin(), rx_buf.begin() + p.consumed);
                return p.resp;
            }
        }

        // Nothing in buffer: handle events to let async callback populate rx_buf
        auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        while (true) {
            auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
                deadline - std::chrono::steady_clock::now()).count();
            if (remaining <= 0) break;
            struct timeval tv = {0, (long)std::max(remaining * 1000, 10000L)};
            libusb_handle_events_timeout(ctx_, &tv);

            if (!rx_buf.empty()) {
                auto p = parse_one(rx_buf.data(), rx_buf.size());
                if (p.complete) {
                    rx_buf.erase(rx_buf.begin(), rx_buf.begin() + p.consumed);
                    return p.resp;
                }
            }
        }
        return {0, 0, 0, {}, 0, false};
    }

    // Send GIP ACK for any packet that has the ACK flag
    void maybe_ack(const Resp& resp, uint32_t data_offset, uint32_t total_sz) {
        if (resp.is_chunked) return; // chunked ACKs handled by caller
        if (resp.opts & 0x10) {
            send_ack(resp.rseq, resp.cmd, data_offset, resp.payload.size(), total_sz);
        }
    }

    // Read auth response with expected auth_cmd.
    // Handles chunked responses (only first chunk has auth_hdr).
    // Returns reassembled auth payload (GIP payloads concatenated).
    // For ACK responses (len=0): returns empty full.
    std::vector<uint8_t> read_auth_response(uint8_t expected_cmd, bool add_to_transcript) {
        std::vector<uint8_t> full;
        bool started = false;
        uint32_t total_size = 0;
        std::vector<uint32_t> received_offsets;

        bool first_chunk = true;
        int initial_wait = 10; // short reads to catch streaming data without losing auth chunks
        int long_wait = 300;   // fallback if short reads don't yield auth data
        for (int i = 0; i < 300; i++) {
            auto resp = read_one(first_chunk ? long_wait : initial_wait);
            fmt::println("    rar: i={} cmd={:02x} opts={:02x} seq={:02x} chunk={} off={} plen={}",
                i, resp.cmd, resp.opts, resp.rseq, resp.is_chunked, resp.chunk_offset, resp.payload.size());
            if (resp.cmd == 0 && resp.opts == 0) { fmt::println("    -> timeout"); continue; }
            if (resp.cmd == 0x01) { fmt::println("    -> GIP ACK"); continue; }
            if (resp.cmd == 0x02) {
                fmt::println("    -> ANNOUNCE, responding with IDENTIFY");
                send_gip(0x04, 0x20, {});
                continue;
            }

            // For non-auth packets during auth: ACK if needed, log, continue
            // (This catches STATUS 0x03, IDENTIFY 0x04, INPUT 0x20, etc.)
            if (resp.cmd != 0x06) {
                maybe_ack(resp, resp.chunk_offset, resp.payload.size());
                continue;
            }

            if (!started) {
                // First chunk: must have auth_hdr(6) with matching auth_cmd
                // Controller sets FROM_CLIENT|ACK bits on ACK responses, mask them
                if (resp.payload.size() < 6) { fmt::println("    -> payload < 6"); continue; }
                uint8_t auth_cmd = resp.payload[3];
                fmt::println("    -> auth raw hdr: ctx{:02x} opts{:02x} err{:02x} cmd{:02x} len{:04x}",
                    resp.payload[0], resp.payload[1], resp.payload[2], auth_cmd,
                    (resp.payload[4]<<8)|resp.payload[5]);
                if ((auth_cmd & 0x3f) != expected_cmd) { fmt::println("    -> cmd mismatch (want {:02x} got {:02x})", expected_cmd, auth_cmd); continue; }
                started = true;
                first_chunk = false;
                fmt::println("    -> started!");
            }

            // Compute ACK values per xone gip_acknowledge_pkt / gip_process_pkt
            // For chunked, first chunk: reset data_offset=0 (xone protocol.c:1674)
            uint32_t data_offset = 0;
            if (resp.is_chunked && !full.empty())
                data_offset = resp.chunk_offset;

            // Save total_size from first chunk (chunk_offset = total when CHUNK_START)
            if (resp.is_chunked && !resp.payload.empty() && total_size == 0)
                total_size = resp.chunk_offset;

            uint32_t ack_total_sz = total_size > 0 ? total_size : resp.payload.size();

            // Send GIP-level ACK per xone protocol.c:
            //   if (hdr->packet_length) {
            //       bool last_chunk = (buf->length == len);
            //       if ((opts & GIP_OPT_ACKNOWLEDGE) || last_chunk)
            //           gip_acknowledge_pkt(...);
            //   }
            // Empty completions (payload empty) are never ACKed.
            bool last_data = total_size > 0 && (data_offset + resp.payload.size() >= total_size);
            bool needs_ack = !resp.payload.empty() && ((resp.opts & 0x10) || last_data);
            if (needs_ack)
                send_ack(resp.rseq, resp.cmd, data_offset, resp.payload.size(), ack_total_sz);

            // Transcript: first chunk skips auth_hdr(6), subsequent chunks add all
            if (add_to_transcript && !resp.payload.empty()) {
                size_t skip = (full.empty()) ? 6 : 0;
                if (resp.payload.size() > skip)
                    transcript.insert(transcript.end(),
                        resp.payload.begin() + skip, resp.payload.end());
            }

            // Deduplicate: track ALL received data offsets
            if (resp.is_chunked && !resp.payload.empty() && total_size > 0) {
                uint32_t track_off = data_offset;
                bool dup = false;
                for (auto& e : received_offsets)
                    if (e == track_off) { dup = true; break; }
                if (!dup) received_offsets.push_back(track_off);
                if (dup) { fmt::println("    -> duplicate, skipping"); continue; }
            }

            // Accumulate all GIP payload fragments in order
            full.insert(full.end(), resp.payload.begin(), resp.payload.end());

            // Done: non-chunked or empty completion
            if (!resp.is_chunked || resp.payload.empty()) break;
        }

        return full;
    }

    // Drain any pending input by handling events and clearing rx_buf
    void drain(int ms = 200) {
        auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
        while (std::chrono::steady_clock::now() < deadline) {
            struct timeval tv = {0, 10000};
            libusb_handle_events_timeout(ctx_, &tv);
            if (!rx_buf.empty()) {
                // drain all data without processing
                rx_buf.clear();
            }
        }
    }
};

// ================================================================
// xone-order trigger test: replicate xone's exact pre-auth sequence
// from usbmon capture (2026-09-10) and see if 0x20 starts flowing.
//
// xone order: IDENTIFY(4B, seq=1) -> ACK-drain descriptor stream ->
//   POWER ON -> LED -> HOST_HELLO -> GET_SERIAL -> RUMBLE-stop ->
//   STATUS + 0x20 (pre-auth!) -> auth continues
//
// Probe's old order (silent): POWER-OFF/ON -> LED -> SERIAL ->
//   HELLO -> ... -> CONTROL_COMPLETE -> RUMBLE -> silence.
//
// Differences under test:
//   (a) pre-auth IDENTIFY with per-chunk GIP ACKs (probe_clear
//       drained WITHOUT acking -> likely protocol stall),
//   (b) RUMBLE-stop BEFORE auth instead of after CONTROL_COMPLETE,
//   (c) 4-byte IDENTIFY variant {04 20 01 00}, no length/payload byte.
int main() {
    setbuf(stdout, nullptr);

    fmt::println("=== xone-order trigger test ===\n");

    libusb_context* ctx = nullptr;
    int r = libusb_init(&ctx);
    fmt::println("libusb_init: {}", r);
    libusb_device_handle* h = libusb_open_device_with_vid_pid(ctx, VID, PID);
    if (!h) { fmt::println("Controller not found"); return 1; }
    fmt::println("Device opened");

    // Genuine USB port reset (like unplug/replug): forces the firmware
    // back to cold state. xone's bind always starts from a reset port;
    // SET_CONFIGURATION on an already-configured device is a host-side
    // no-op and does NOT reset firmware state. This is the real reset.
    fmt::println("USB port reset (cold)...");
    r = libusb_reset_device(h);
    fmt::println("  libusb_reset_device: {}", r);
    std::this_thread::sleep_for(std::chrono::milliseconds(1000));

    // USB reset invalidates the handle state: re-open by VID/PID.
    libusb_close(h);
    h = nullptr;
    for (int i = 0; i < 20 && !h; i++) {
        h = libusb_open_device_with_vid_pid(ctx, VID, PID);
        if (!h) std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
    if (!h) { fmt::println("Controller vanished after reset!"); return 1; }
    fmt::println("Device re-opened after reset");

    if (libusb_kernel_driver_active(h, 0) == 1)
        libusb_detach_kernel_driver(h, 0);
    if (libusb_kernel_driver_active(h, 1) == 1)
        libusb_detach_kernel_driver(h, 1);

    // USB-level reset to pristine state, exactly like xone's probe:
    // SET_CONFIGURATION(1) + SET_INTERFACE(if1, alt0) [+ if0, alt0].
    // The HyperX never streams 0x20 without this; every xone bind
    // sends it, no userspace attempt ever did. Prime suspect.
    fmt::println("USB reset: set_configuration + set_interface...");
    r = libusb_set_configuration(h, 1);
    fmt::println("  set_configuration(1): {}", r);
    r = libusb_set_interface_alt_setting(h, 1, 0);
    fmt::println("  set_interface(1, 0): {}", r);
    r = libusb_set_interface_alt_setting(h, 0, 0);
    fmt::println("  set_interface(0, 0): {}", r);

    r = libusb_claim_interface(h, 0);
    fmt::println("claim_interface(0): {}", r);

    Probe p{h, ctx};
    // p.seq starts at 1 -> IDENTIFY goes out as 04 20 01 00, like xone.

    // ---- Step 1: IDENTIFY (4-byte variant, empty payload) ----
    fmt::println("Sending IDENTIFY (xone 4-byte variant)...");
    p.send_gip(0x04, 0x20, {});

    // ---- Step 2: drain descriptor stream WITH per-chunk ACKs ----
    // (xone ACKs every chunk; probe_clear just discarded -> stall?)
    fmt::println("Draining identify stream with ACKs...");
    {
        uint32_t total_size = 0;
        int drained = 0;
        for (int i = 0; i < 400; i++) {
            auto resp = p.read_one(300);
            if (resp.cmd == 0 && resp.opts == 0) {
                fmt::println("  drain: timeout after {} packets", drained);
                break;
            }
            if (resp.cmd == 0x01) continue; // GIP ACK, ignore
            if (resp.cmd != 0x04) {
                p.maybe_ack(resp, resp.chunk_offset, resp.payload.size());
                continue;
            }
            if (resp.payload.empty()) {
                fmt::println("  drain: empty completion (total {} packets)", drained);
                break;
            }
            drained++;
            uint32_t data_offset = 0;
            if (resp.is_chunked && drained > 1)
                data_offset = resp.chunk_offset;
            if (resp.is_chunked && total_size == 0)
                total_size = resp.chunk_offset;
            uint32_t ack_total = total_size > 0 ? total_size : (uint32_t)resp.payload.size();
            bool last = total_size > 0 && (data_offset + resp.payload.size() >= total_size);
            if (!resp.payload.empty() && ((resp.opts & 0x10) || last))
                p.send_ack(resp.rseq, resp.cmd, data_offset, resp.payload.size(), ack_total);
            if (drained <= 3)
                fmt::println("  drain {}: plen={} chunk={} off={}", drained,
                             resp.payload.size(), resp.is_chunked, resp.chunk_offset);
        }
        fmt::println("  drained {} identify packets", drained);
    }

    // ---- Step 3: POWER ON ----
    fmt::println("Sending POWER ON...");
    p.send_gip(0x05, 0x20, {0x00});
    std::this_thread::sleep_for(std::chrono::milliseconds(100));

    // ---- Step 4: LED (ON, brightness 0x14) ----
    fmt::println("Sending LED...");
    p.send_gip(0x0a, 0x20, {0x00, 0x01, 0x14});

    // ---- Step 5: HOST_HELLO (40B: random32 + 8 zeros) ----
    FILE* urand = fopen("/dev/urandom", "r");
    fread(p.host_random, 1, 32, urand);
    fclose(urand);
    fmt::println("Sending HOST_HELLO...");
    {
        std::vector<uint8_t> hello_data;
        hello_data.insert(hello_data.end(), p.host_random, p.host_random + 32);
        hello_data.insert(hello_data.end(), 8, 0);
        p.auth_send(0x01, hello_data);
    }

    // ---- Step 6: GET_SERIAL ----
    fmt::println("Sending GET_SERIAL...");
    p.send_gip(0x1e, 0x20, {0x04});

    // ---- Step 7: RUMBLE-stop (xone exact bytes) ----
    fmt::println("Sending RUMBLE-stop (pre-auth, like xone)...");
    p.send_gip(0x09, 0x00, {0x00, 0x0f, 0x00, 0x00, 0x00, 0x00, 0xff, 0x00, 0xeb});

    // ---- Step 8: consume + ACK the HELLO ACK (xone does this via
    // its bus layer before anything else; without the ACK the
    // controller just retransmits instead of sending STATUS/0x20) ----
    fmt::println("Reading HELLO ACK...");
    auto hello_ack = p.read_auth_response(0x01, false);
    fmt::println("  HELLO ACK: {} bytes", hello_ack.size());

    // ---- Step 9: watch for 0x20 (no further auth needed for trigger) ----
    p.drain(200);
    fmt::println("\nWatching for 0x20 input reports (15s, move sticks!)...");
    bool got_input = false;
    int status_count = 0;
    for (int i = 0; i < 300; i++) {
        auto resp = p.read_one(50);
        if (resp.cmd == 0x20 && resp.payload.size() >= 12) {
            got_input = true;
            uint16_t btn = resp.payload[0] | (resp.payload[1] << 8);
            fmt::println("  *** INPUT #{}, btn=0x{:04x} plen={} ***",
                         i, btn, resp.payload.size());
            if (i > 5) break; // seen enough, stop early
        } else if (resp.cmd == 0x03) {
            status_count++;
            if (status_count <= 3) {
                fmt::print("  STATUS:");
                for (auto b : resp.payload) fmt::print(" {:02x}", b);
                fmt::println("");
            }
        } else if (resp.cmd == 0x02) {
            fmt::println("  ANNOUNCE (sending IDENTIFY)...");
            p.send_gip(0x04, 0x20, {});
        } else if (resp.cmd == 0x06) {
            // Auth packet (e.g. HELLO ACK retransmit): ACK it so the
            // controller can advance instead of stalling.
            p.maybe_ack(resp, 0, resp.payload.size());
            fmt::println("  AUTH cmd=06 (acked), plen={}", (int)resp.payload.size());
        } else if (resp.cmd != 0) {
            fmt::print("  IN cmd={:02x} opts={:02x} seq={:02x} plen={}:",
                       resp.cmd, resp.opts, resp.rseq, (int)resp.payload.size());
            for (size_t k = 0; k < resp.payload.size() && k < 16; k++)
                fmt::print(" {:02x}", resp.payload[k]);
            fmt::println("");
        }
    }
    if (got_input)
        fmt::println("\n*** 0x20 TRIGGERED PRE-AUTH: xone order confirmed! ***");
    else
        fmt::println("\nNo 0x20 (status={}). Trigger theory NOT confirmed.", status_count);

    p.stop_async_read();
    libusb_release_interface(h, 0);
    libusb_close(h);
    libusb_exit(ctx);
    return 0;
}
