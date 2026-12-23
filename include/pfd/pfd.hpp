#pragma once

#include <array>
#include <cstdint>
#include <istream>
#include <span>
#include <string>
#include <vector>

#include "crypto.hpp"


/// The Secure File ID of Minecraft: PlayStation 3 Edition, the same for every region.
inline constexpr std::array<uint8_t, 16> MINECRAFT_PS3_SECURE_ID = {
        0xEE, 0xA9, 0x37, 0xCC, 0x5B, 0xD4, 0xD9, 0x0D,
        0x55, 0xED, 0x25, 0x31, 0xFA, 0x33, 0xBD, 0xC4};


/**
 * PARAM.PFD, the database that signs the protected files of a PS3 save.
 *
 * 0x0000  magic, version, header IV
 * 0x0020  encrypted header: bottom hash, top hash, hash key, 4 bytes
 * 0x0060  capacity, reserved, used, then one entry index per bucket (the "x table")
 * 0x0240  the entries, 272 bytes each
 * 0x7B60  one hash per bucket (the "y table")
 *
 * Every number is big endian.
 *
 * To resign an existing save, load its PARAM.PFD, set `secureID` and call `rebuild`.
 * To sign a new one, call `create`, then `encrypt` and `sign` each file, then `serialize`.
 */
class ParamPFD {
public:
    using Bytes = pfd::Bytes;
    using View = pfd::View;
    using Hash = pfd::Hash;

    struct Entry {
        uint64_t                  next{};     ///< next entry of the same bucket, or "reserved" for none
        std::string               name;
        std::array<uint8_t, 7>    pad0{};
        std::array<uint8_t, 64>   encKey{};
        std::array<Hash, 4>       hashes{};
        std::array<uint8_t, 40>   pad1{};
        uint64_t                  size{};     ///< size of the file before encryption

        /// the whole 272 byte entry
        [[nodiscard]] Bytes raw() const;
        /// the 257 bytes a bucket's hash covers: the entry without `next` and `pad0`
        [[nodiscard]] Bytes hashData() const;
    };

    explicit ParamPFD(const std::string& filepath);
    explicit ParamPFD(View buf);
    explicit ParamPFD(std::istream& input);

    /// Makes a new database for these files, with new random keys.
    [[nodiscard]] static ParamPFD create(const std::vector<std::string>& names);

    std::array<uint8_t, 16> secureID{};
    /// The ID of the console. PARAM.SFO's second hash is made with it; leave it empty if it is not known.
    Bytes consoleID;

    [[nodiscard]] const std::vector<Entry>& entries() const { return m_entries; }

    // In memory. These throw if the file is not in the database.
    [[nodiscard]] Bytes encrypt(const std::string& name, View plain);
    [[nodiscard]] Bytes decrypt(const std::string& name, View cipher) const;
    /// Stores the hashes of a file, given the bytes that will be on disk (encrypted, unless it is PARAM.SFO).
    void sign(const std::string& name, View onDisk);
    /// Works out the bucket, bottom and top hashes, and returns the finished PARAM.PFD.
    [[nodiscard]] Bytes serialize();

    // On a save folder.
    bool validateAll(const std::string& root, bool fix);
    bool decryptFile(const std::string& root, const std::string& name, Bytes& out) const;
    bool encryptFile(const std::string& root, const std::string& name, View plain);
    int  decryptAll (const std::string& root) const;
    int  encryptAll (const std::string& root);
    /// Signs the save again and writes PARAM.PFD. `encrypt`: the files are decrypted, encrypt them first.
    bool rebuild    (const std::string& root, bool encrypt);

private:
    ParamPFD() = default;
    void load(View buf);

    [[nodiscard]] const Entry* find(const std::string& name) const;
    [[nodiscard]] Entry& get(const std::string& name);
    [[nodiscard]] const Entry& get(const std::string& name) const;

    [[nodiscard]] uint64_t bucketOf(const std::string& name) const;
    [[nodiscard]] Hash bucketHash(size_t bucket) const;
    [[nodiscard]] Bytes tableBytes() const;
    [[nodiscard]] Hash topHash() const;
    [[nodiscard]] Hash bottomHash() const;
    [[nodiscard]] Hash realKey() const;
    [[nodiscard]] std::array<Hash, 4> fileHashes(const std::string& name, View onDisk) const;
    [[nodiscard]] pfd::Block entryKeyIV() const;
    [[nodiscard]] pfd::Aes128 fileCipher(const Entry& e) const;

    uint64_t                m_version{};
    pfd::Block              m_headerIV{};
    Hash                    m_bottomHash{};
    Hash                    m_topHash{};
    Hash                    m_hashKey{};
    std::array<uint8_t, 4>  m_headerPad{};
    uint64_t                m_capacity{};
    uint64_t                m_reserved{};
    std::vector<uint64_t>   m_xTable;
    std::vector<Entry>      m_entries;
    std::vector<Hash>       m_yTable;
};
