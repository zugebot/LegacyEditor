#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <vector>


/// The SHA-1, HMAC-SHA1 and AES-128 that PARAM.PFD needs, so the project does not depend on OpenSSL.
namespace pfd {

    using Bytes = std::vector<uint8_t>;
    using View = std::span<const uint8_t>;
    using Hash = std::array<uint8_t, 20>;
    using Block = std::array<uint8_t, 16>;


    inline Hash sha1(const View data) {
        uint32_t h[5] = {0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0};
        auto rol = [](const uint32_t v, const int n) { return (v << n) | (v >> (32 - n)); };

        Bytes msg(data.begin(), data.end());
        const uint64_t bits = static_cast<uint64_t>(data.size()) * 8;
        msg.push_back(0x80);
        while (msg.size() % 64 != 56) { msg.push_back(0); }
        for (int i = 7; i >= 0; --i) { msg.push_back(static_cast<uint8_t>(bits >> (8 * i))); }

        for (size_t p = 0; p < msg.size(); p += 64) {
            uint32_t w[80];
            for (size_t i = 0; i < 16; ++i) {
                const uint8_t* m = &msg[p + 4 * i];
                w[i] = uint32_t(m[0]) << 24 | uint32_t(m[1]) << 16 | uint32_t(m[2]) << 8 | uint32_t(m[3]);
            }
            for (size_t i = 16; i < 80; ++i) {
                w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
            }
            uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
            for (int i = 0; i < 80; ++i) {
                uint32_t f, k;
                if (i < 20)      { f = (b & c) | (~b & d);          k = 0x5A827999; }
                else if (i < 40) { f = b ^ c ^ d;                   k = 0x6ED9EBA1; }
                else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDC; }
                else             { f = b ^ c ^ d;                   k = 0xCA62C1D6; }
                const uint32_t t = rol(a, 5) + f + e + k + w[i];
                e = d; d = c; c = rol(b, 30); b = a; a = t;
            }
            h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
        }

        Hash out{};
        for (size_t i = 0; i < 20; ++i) { out[i] = static_cast<uint8_t>(h[i / 4] >> (24 - 8 * (i % 4))); }
        return out;
    }


    inline Hash hmacSha1(const View key, const View data) {
        std::array<uint8_t, 64> k{};
        if (key.size() > k.size()) {
            const Hash h = sha1(key);
            std::memcpy(k.data(), h.data(), h.size());
        } else if (!key.empty()) {
            std::memcpy(k.data(), key.data(), key.size());
        }

        Bytes inner, outer;
        inner.reserve(k.size() + data.size());
        for (const uint8_t b: k) {
            inner.push_back(b ^ 0x36);
            outer.push_back(b ^ 0x5C);
        }
        inner.insert(inner.end(), data.begin(), data.end());
        const Hash h = sha1(inner);
        outer.insert(outer.end(), h.begin(), h.end());
        return sha1(outer);
    }


    class Aes128 {
        std::array<uint8_t, 256> m_sbox{};
        std::array<uint8_t, 256> m_inverse{};
        std::array<uint8_t, 176> m_roundKeys{};

        static uint8_t rol8(const uint8_t v, const int n) { return static_cast<uint8_t>((v << n) | (v >> (8 - n))); }

        static uint8_t mul(uint8_t a, uint8_t b) {
            uint8_t out = 0;
            for (; b; b >>= 1) {
                if (b & 1) { out ^= a; }
                a = static_cast<uint8_t>((a << 1) ^ ((a & 0x80) ? 0x1B : 0));
            }
            return out;
        }

        void addKey(Block& s, const size_t round) const {
            for (size_t i = 0; i < 16; ++i) { s[i] ^= m_roundKeys[16 * round + i]; }
        }

        static void mix(Block& s, const uint8_t a, const uint8_t b, const uint8_t c, const uint8_t d) {
            for (size_t col = 0; col < 16; col += 4) {
                const std::array<uint8_t, 4> v{s[col], s[col + 1], s[col + 2], s[col + 3]};
                for (size_t r = 0; r < 4; ++r) {
                    s[col + r] = mul(v[r], a) ^ mul(v[(r + 1) % 4], b) ^ mul(v[(r + 2) % 4], c) ^ mul(v[(r + 3) % 4], d);
                }
            }
        }

    public:
        explicit Aes128(const Block& key) {
            uint8_t p = 1, q = 1; // p * q == 1 at every step
            do {
                p = mul(p, 3);
                q = mul(q, 0xF6);
                m_sbox[p] = q ^ rol8(q, 1) ^ rol8(q, 2) ^ rol8(q, 3) ^ rol8(q, 4) ^ 0x63;
            } while (p != 1);
            m_sbox[0] = 0x63;
            for (size_t i = 0; i < 256; ++i) { m_inverse[m_sbox[i]] = static_cast<uint8_t>(i); }

            std::memcpy(m_roundKeys.data(), key.data(), 16);
            uint8_t rcon = 1;
            for (size_t i = 16; i < 176; i += 4) {
                std::array<uint8_t, 4> t{};
                std::memcpy(t.data(), &m_roundKeys[i - 4], 4);
                if (i % 16 == 0) {
                    t = {static_cast<uint8_t>(m_sbox[t[1]] ^ rcon), m_sbox[t[2]], m_sbox[t[3]], m_sbox[t[0]]};
                    rcon = mul(rcon, 2);
                }
                for (size_t j = 0; j < 4; ++j) { m_roundKeys[i + j] = m_roundKeys[i - 16 + j] ^ t[j]; }
            }
        }

        [[nodiscard]] Block encrypt(Block s) const {
            addKey(s, 0);
            for (size_t round = 1; round <= 10; ++round) {
                Block t;
                for (size_t i = 0; i < 16; ++i) { t[i] = m_sbox[s[(i + 4 * (i % 4)) % 16]]; }
                s = t;
                if (round != 10) { mix(s, 2, 3, 1, 1); }
                addKey(s, round);
            }
            return s;
        }

        [[nodiscard]] Block decrypt(Block s) const {
            for (size_t round = 10; round >= 1; --round) {
                addKey(s, round);
                if (round != 10) { mix(s, 14, 11, 13, 9); }
                Block t;
                for (size_t i = 0; i < 16; ++i) { t[(i + 4 * (i % 4)) % 16] = m_inverse[s[i]]; }
                s = t;
            }
            addKey(s, 0);
            return s;
        }

        /// `data` must be a whole number of 16 byte blocks.
        [[nodiscard]] Bytes encryptCBC(const View data, Block iv) const {
            Bytes out(data.size());
            for (size_t p = 0; p + 16 <= data.size(); p += 16) {
                for (size_t i = 0; i < 16; ++i) { iv[i] ^= data[p + i]; }
                iv = encrypt(iv);
                std::memcpy(&out[p], iv.data(), 16);
            }
            return out;
        }

        /// `data` must be a whole number of 16 byte blocks.
        [[nodiscard]] Bytes decryptCBC(const View data, Block iv) const {
            Bytes out(data.size());
            for (size_t p = 0; p + 16 <= data.size(); p += 16) {
                Block cipher;
                std::memcpy(cipher.data(), &data[p], 16);
                const Block plain = decrypt(cipher);
                for (size_t i = 0; i < 16; ++i) { out[p + i] = plain[i] ^ iv[i]; }
                iv = cipher;
            }
            return out;
        }
    };
}
