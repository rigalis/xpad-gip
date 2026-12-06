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
int main() {
    setbuf(stdout, nullptr); // unbuffered for debug output

    fmt::println("=== GIP Auth v1 Handshake ===\n");

    libusb_context* ctx = nullptr;
    int r = libusb_init(&ctx);
    fmt::println("libusb_init: {}", r);
    libusb_device_handle* h = libusb_open_device_with_vid_pid(ctx, VID, PID);
    if (!h) { fmt::println("Controller not found"); return 1; }
    fmt::println("Device opened");

    if (libusb_kernel_driver_active(h, 0) == 1)
        libusb_detach_kernel_driver(h, 0);
    r = libusb_claim_interface(h, 0);
    fmt::println("claim_interface(0): {}", r);

    Probe p{h, ctx};

    // Genuine USB port reset (like unplug/replug): forces the firmware
    // back to cold state. xone's bind always starts from a reset port.
    // Proven by probe_xone_order: without this, no STATUS/0x20 ever;
    // with it, both arrive pre-auth. SET_CONFIGURATION alone is a
    // host-side no-op when already configured and is NOT sufficient.
    fmt::println("USB port reset (cold)...");
    fmt::println("  libusb_reset_device: {}", libusb_reset_device(h));
    std::this_thread::sleep_for(std::chrono::milliseconds(1000));

    // Reset re-enumerates: re-open by VID/PID.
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
    r = libusb_claim_interface(h, 0);
    fmt::println("claim_interface(0): {}", r);

    // ---- Step 0: IDENTIFY + ACK-drain (xone pre-auth order) ----
    // The 4-byte variant {04 20 01 00} (seq=1, empty payload). Every
    // descriptor chunk MUST be GIP-ACKed or the controller stalls.
    fmt::println("Sending IDENTIFY...");
    p.send_gip(0x04, 0x20, {});
    {
        uint32_t total_size = 0;
        int drained = 0;
        for (int i = 0; i < 400; i++) {
            auto resp = p.read_one(300);
            if (resp.cmd == 0 && resp.opts == 0) break;
            if (resp.cmd == 0x01) continue;
            if (resp.cmd != 0x04) {
                p.maybe_ack(resp, resp.chunk_offset, resp.payload.size());
                continue;
            }
            if (resp.payload.empty()) break; // empty completion
            drained++;
            uint32_t data_offset = (resp.is_chunked && drained > 1)
                ? resp.chunk_offset : 0;
            if (resp.is_chunked && total_size == 0)
                total_size = resp.chunk_offset;
            uint32_t ack_total = total_size > 0
                ? total_size : (uint32_t)resp.payload.size();
            bool last = total_size > 0 &&
                (data_offset + resp.payload.size() >= total_size);
            if (!resp.payload.empty() && ((resp.opts & 0x10) || last))
                p.send_ack(resp.rseq, resp.cmd, data_offset,
                           resp.payload.size(), ack_total);
        }
        fmt::println("  drained {} identify packets", drained);
    }

    // ---- Step 1: POWER ON + LED (xone order) ----
    fmt::println("Sending POWER ON...");
    p.send_gip(0x05, 0x20, {0x00}); // GIP_PWR_ON
    fmt::println("Sending LED...");
    p.send_gip(0x0a, 0x20, {0x00, 0x01, 0x14}); // LED solid on, brightness 0x14

    FILE* urand = fopen("/dev/urandom", "r");

    // ---- Step 2: HOST_HELLO, then SERIAL, then pre-auth RUMBLE-stop ----
    // (xone order; the early rumble is what kick-starts 0x20 streaming)
    fread(p.host_random, 1, 32, urand);
    fmt::println("Sending HOST_HELLO...");
    std::vector<uint8_t> hello_data;
    hello_data.insert(hello_data.end(), p.host_random, p.host_random + 32);
    hello_data.insert(hello_data.end(), 8, 0);
    p.auth_send(0x01, hello_data);

    // GET_SERIAL + RUMBLE-stop AFTER hello (xone order, not before)
    fmt::println("Sending GET_SERIAL...");
    p.send_gip(0x1e, 0x20, {0x04});
    fmt::println("Sending pre-auth RUMBLE-stop...");
    p.send_gip(0x09, 0x00,
               {0x00, 0x0f, 0x00, 0x00, 0x00, 0x00, 0xff, 0x00, 0xeb});

    // Read HELLO ACK (auth_cmd=0x01, FROM_CLIENT|ACK)
    fmt::println("Waiting for HELLO ACK...");
    auto hello_resp = p.read_auth_response(0x01, false);
    fmt::println("  HELLO response: {} bytes", hello_resp.size());
    if (hello_resp.size() >= 6) {
        fmt::println("  Auth: ctx={:02x} opts={:02x} err={:02x} cmd={:02x} len={}",
            hello_resp[0], hello_resp[1], hello_resp[2], hello_resp[3],
            (hello_resp[4] << 8) | hello_resp[5]);
    }

    // ---- Step 3: REQUEST CLIENT_HELLO ----
    fmt::println("Requesting CLIENT_HELLO...");
    p.auth_request(0x02, 80);
    auto ch = p.read_auth_response(0x02, true);
    fmt::println("  CLIENT_HELLO: {} bytes", ch.size());
    if (ch.size() > 36) {
        // Response: handshake_hdr(6) + data_hdr(4) + random(32) + unk(N)
        memcpy(p.client_random, ch.data() + 10, 32);
        fmt::print("  Client random: ");
        for (int i = 0; i < 32; i++) fmt::print("{:02x}", p.client_random[i]);
        fmt::println("");
    } else {
        fmt::println("  CLIENT_HELLO too small ({})!", ch.size());
    }

    // ---- Step 4: REQUEST CERTIFICATE ----
    fmt::println("Requesting CERTIFICATE...");
    p.auth_request(0x03, 1024);
    auto cert = p.read_auth_response(0x03, true);
    fmt::println("  CERTIFICATE: {} bytes", cert.size());

    // ---- Step 5: Extract RSA pubkey from certificate ----
    fmt::println("Extracting RSA pubkey...");
    // Certificate data starts after handshake_hdr(6) + data_hdr(4) = offset 10
    size_t cert_data_off = 10;
    if (cert.size() <= cert_data_off) { fmt::println("Certificate payload too small, got {} bytes", cert.size()); return 1; }
    auto cert_data = std::vector<uint8_t>(cert.begin() + cert_data_off, cert.end());
    fmt::println("  Certificate payload: {} bytes", cert_data.size());

    uint8_t asn1_seq[] = {0x30, 0x82, 0x01, 0x0a};
    int found = -1;
    for (size_t i = 0; i + 4 <= cert_data.size(); i++) {
        if (memcmp(cert_data.data() + i, asn1_seq, 4) == 0) { found = i; break; }
    }
    if (found < 0) { fmt::println("ASN.1 marker not found!"); return 1; }
    fmt::println("  Found at offset {}", found);
    if (found + 270 > (int)cert_data.size()) { fmt::println("Certificate too short"); return 1; }

    fmt::print("  SPKI bytes ahead of marker: ");
    for (int i = 0; i < 20; i++) fmt::print("{:02x}", cert_data[found + i]);
    fmt::println("");

    std::vector<uint8_t> spki(cert_data.begin() + found, cert_data.begin() + found + 270);
    BIO* bio = BIO_new_mem_buf(spki.data(), spki.size());
    RSA* rsa = d2i_RSA_PUBKEY_bio(bio, nullptr);
    BIO_free(bio);
    if (!rsa) {
        bio = BIO_new_mem_buf(spki.data(), spki.size());
        rsa = d2i_RSAPublicKey_bio(bio, nullptr);
        BIO_free(bio);
    }
    fmt::print("  Cert first bytes: ");
    for (int i = 0; i < 16; i++) fmt::print("{:02x}", cert_data[i]);
    fmt::println("");

    if (!rsa) {
        fmt::println("Trying to parse full cert with d2i_X509...");
        const uint8_t* cp = cert_data.data();
        X509* x509 = d2i_X509(nullptr, &cp, cert_data.size());
        if (x509) {
            EVP_PKEY* pkey = X509_get_pubkey(x509);
            rsa = EVP_PKEY_get1_RSA(pkey);
            EVP_PKEY_free(pkey);
            X509_free(x509);
            fmt::println("  X509 parse: {}", rsa ? "OK" : "failed");
        } else {
            fmt::println("  X509 parse failed");
            ERR_print_errors_fp(stderr);
        }
    }
    if (!rsa) {
        fmt::println("Manual BN extraction (Microsoft non-standard SPKI)");

        // Parse n from SEQUENCE: skip 4-byte SEQUENCE hdr (30 82 01 0a)
        // SEQUENCE content = { INTEGER_n(4+257 bytes) + 5 remaining }
        size_t pos = 4;
        if (spki[pos] != 0x02) { fmt::println("Expected INTEGER at SPKI+4"); return 1; }
        pos++;
        size_t n_len = 0;
        if (spki[pos] & 0x80) {
            size_t extra = spki[pos] & 0x7f;
            for (size_t i = 0; i < extra; i++)
                n_len = (n_len << 8) + spki[pos + 1 + i];
            pos += 1 + extra;
        } else { n_len = spki[pos]; pos++; }
        const uint8_t* n_data = spki.data() + pos;
        if (n_len > 0 && n_data[0] == 0) { n_data++; n_len--; }
        fmt::println("  n: {} bytes", n_len);

        BIGNUM* bn_n = BN_bin2bn(n_data, n_len, nullptr);
        BIGNUM* bn_e = BN_new();
        BN_set_word(bn_e, 65537);
        rsa = RSA_new();
        RSA_set0_key(rsa, bn_n, bn_e, nullptr);
        fmt::println("  Manual RSA construction: {}", rsa ? "OK" : "failed");
    }
    if (!rsa) { fmt::println("RSA still failed"); return 1; }
    fmt::println("  RSA: {} bits", RSA_size(rsa) * 8);

    // ---- Step 6: RSA encrypt PMS ----
    fmt::println("Generating PMS...");
    uint8_t pms[48];
    fread(pms, 1, 48, urand);
    fclose(urand);

    fmt::println("RSA encrypt via RSA_public_encrypt (PKCS1_PADDING)...");
    std::vector<uint8_t> encrypted(256);
    {
        int r = RSA_public_encrypt(48, pms, encrypted.data(), rsa, RSA_PKCS1_PADDING);
        if (r != 256) {
            fmt::println("RSA_public_encrypt failed: r={}", r);
            ERR_print_errors_fp(stderr);
            return 1;
        }
        fmt::println("  Encrypted PMS: {} bytes", r);
    }

    // ---- Step 7: Compute Master Secret ----
    std::vector<uint8_t> seed;
    seed.insert(seed.end(), p.host_random, p.host_random + 32);
    seed.insert(seed.end(), p.client_random, p.client_random + 32);
    p.master_secret = prf2(pms, 48, "Master Secret", seed.data(), seed.size(), 48);
    fmt::println("  Master Secret computed!");

    // ---- Step 8: Send HOST_SECRET ----
    fmt::println("Sending HOST_SECRET...");
    p.auth_send(0x05, encrypted);

    // Wait for SECRET ACK (all ACKs use auth_cmd=0x01, per xone auth.c)
    fmt::println("Waiting for SECRET ACK...");
    auto secret_ack = p.read_auth_response(0x01, false);
    fmt::println("  SECRET ACK: {} bytes", secret_ack.size());

    // ---- Step 9: Send HOST_FINISH ----
    auto t_hash = sha2(p.transcript.data(), p.transcript.size());
    auto host_finish = prf2(p.master_secret.data(), p.master_secret.size(),
                             "Host Finished", t_hash.data(), t_hash.size(), 32);
    fmt::println("Sending HOST_FINISH...");
    p.auth_send(0x07, host_finish);

    // Wait for FINISH ACK (all ACKs use auth_cmd=0x01)
    fmt::println("Waiting for FINISH ACK...");
    auto finish_ack = p.read_auth_response(0x01, false);
    fmt::println("  FINISH ACK: {} bytes", finish_ack.size());

    // ---- Step 10: REQUEST CLIENT_FINISH ----
    fmt::println("Requesting CLIENT_FINISH...");
    p.auth_request(0x08, 64);
    auto cf = p.read_auth_response(0x08, false);
    fmt::println("  CLIENT_FINISH: {} bytes", cf.size());

    // ---- Step 11: Verify CLIENT_FINISH ----
    // CLIENT_FINISH: handshake_hdr(6) + data_hdr(4) + PRF(32) + unk(32)
    size_t cf_data_off = 10;
    std::vector<uint8_t> cf_data;
    if (cf.size() > cf_data_off)
        cf_data.assign(cf.begin() + cf_data_off, cf.end());
    if (cf_data.size() >= 32) {
        t_hash = sha2(p.transcript.data(), p.transcript.size());
        auto expected = prf2(p.master_secret.data(), p.master_secret.size(),
                              "Device Finished", t_hash.data(), t_hash.size(), 32);
        bool ok = (memcmp(cf_data.data(), expected.data(), 32) == 0);
        fmt::println("\n*** CLIENT_FINISH {} ***",
            ok ? "VERIFIED! AUTH SUCCESS!" : "MISMATCH!");
        if (!ok) {
            fmt::print("  Got:      "); for (int i = 0; i < 32; i++) fmt::print("{:02x}", cf_data[i]);
            fmt::print("\n  Expected: "); for (int i = 0; i < 32; i++) fmt::print("{:02x}", expected[i]);
            fmt::println("");
        }
    } else {
        fmt::println("\n*** CLIENT_FINISH too small: {} bytes ***", cf_data.size());
    }

    // ---- Step 12: Derive session key & CONTROL_COMPLETE ----
    std::vector<uint8_t> seed2;
    seed2.insert(seed2.end(), p.host_random, p.host_random + 32);
    seed2.insert(seed2.end(), p.client_random, p.client_random + 32);
    auto session_key = prf2(p.master_secret.data(), p.master_secret.size(),
                             "EXPORTER DAWN data channel session key for controller",
                             seed2.data(), seed2.size(), 16);
    fmt::print("  Session key: ");
    for (auto b : session_key) fmt::print("{:02x}", b);
    fmt::println("");

    // CONTROL_COMPLETE (xone gip_auth_send_complete)
    fmt::println("Sending CONTROL_COMPLETE...");
    p.send_gip(0x06, 0x20, {0x01, 0x00});

    // ---- Step 13: Read 0x20 input reports! ----
    // NOTE: no post-COMPLETE rumble here. xone sends rumble-stop exactly
    // once (pre-auth); steady-state captures show ZERO host->controller
    // packets during streaming. An extra rumble appears to wedge the
    // HyperX back into silence.

    fmt::println("\nWaiting for 0x20 input reports (60s)...");
    bool got_input = false;
    int input_count = 0;
    for (int i = 0; i < 1200; i++) {
        if (i % 100 == 0) {
            // Audible + visible cue: the watch window is open NOW.
            fmt::println("\a>>> WIGGLE THE STICKS / MASH BUTTONS NOW <<< ({}/12)", i / 100 + 1);
        }
        auto resp = p.read_one(50);
        if (resp.cmd == 0x20 && resp.payload.size() >= 12) {
            got_input = true;
            uint16_t btn = resp.payload[0] | (resp.payload[1] << 8);
            int16_t lx = resp.payload[4] | (resp.payload[5] << 8);
            int16_t ly = resp.payload[6] | (resp.payload[7] << 8);
            int16_t rx = resp.payload[8] | (resp.payload[9] << 8);
            int16_t ry = resp.payload[10] | (resp.payload[11] << 8);
            fmt::println("INPUT: btn=0x{:04x} lx={:5d} ly={:5d} rx={:5d} ry={:5d}",
                btn, lx, ly, rx, ry);
            if (++input_count >= 3) break; // proven: stop early
        } else if (resp.cmd == 0x03) {
            fmt::print("STATUS:");
            for (auto b : resp.payload) fmt::print(" {:02x}", b);
            fmt::println("");
        } else if (resp.cmd == 0x02) {
            fmt::print("ANNOUNCE:");
            for (auto b : resp.payload) fmt::print(" {:02x}", b);
            fmt::println(" (sending IDENTIFY)");
            p.send_gip(0x04, 0x20, {});
        } else if (resp.cmd != 0) {
            fmt::print("IN cmd={:02x} opts={:02x} seq={:02x} plen={:3d}:", resp.cmd, resp.opts, resp.rseq, int(resp.payload.size()));
            for (auto b : resp.payload) fmt::print(" {:02x}", b);
            fmt::println("");
        }
    }
    if (!got_input)
        fmt::println("No 0x20 input reports received after auth.");
    if (!p.rx_buf.empty()) {
        fmt::print("Leftover rx_buf ({}b):", p.rx_buf.size());
        for (auto b : p.rx_buf) fmt::print(" {:02x}", b);
        fmt::println("");
    }

    p.stop_async_read();
    libusb_release_interface(h, 0);
    libusb_close(h);
    libusb_exit(ctx);
    return 0;
}
