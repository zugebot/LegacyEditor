#include "pfd.hpp"

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <random>
#include <stdexcept>
#include <utility>


static constexpr uint64_t PFD_MAGIC = 0x50464442; // "PFDB"
static constexpr size_t PFD_SIZE = 0x8000;
static constexpr size_t HEADER_SIZE = 0x60;
static constexpr size_t ENTRY_SIZE = 272;
static constexpr size_t NAME_SIZE = 65;
static constexpr uint64_t DEFAULT_CAPACITY = 57;
static constexpr uint64_t DEFAULT_RESERVED = 114;
static const std::string PARAM_SFO = "PARAM.SFO";

static constexpr pfd::Block SYSCON_KEY{
        0xD4, 0x13, 0xB8, 0x96, 0x63, 0xE1, 0xFE, 0x9F, 0x75, 0x14, 0x3D, 0x3B, 0xB4, 0x56, 0x52, 0x74};
static constexpr pfd::Hash KEYGEN_KEY{
        0x6B, 0x1A, 0xCE, 0xA2, 0x46, 0xB7, 0x45, 0xFD, 0x8F, 0x93,
        0x76, 0x3B, 0x92, 0x05, 0x94, 0xCD, 0x53, 0x48, 0x3B, 0x82};

// PARAM.SFO is not hashed with the game's Secure File ID, but with these keys and the console's ID.
static constexpr pfd::Hash SAVEGAME_PARAM_SFO_KEY{
        0x0C, 0x08, 0x00, 0x0E, 0x09, 0x05, 0x04, 0x04, 0x0D, 0x01,
        0x0F, 0x00, 0x04, 0x06, 0x02, 0x02, 0x09, 0x06, 0x0D, 0x03};
static constexpr pfd::Block DISC_HASH_KEY{
        0xD1, 0xC1, 0xE1, 0x0B, 0x9C, 0x54, 0x7E, 0x68, 0x9B, 0x80, 0x5D, 0xCD, 0x97, 0x10, 0xCE, 0x8D};
static constexpr std::array<uint8_t, 8> AUTHENTICATION_ID{0x10, 0x10, 0x00, 0x00, 0x01, 0x00, 0x00, 0x03};


// ──────────────────────────────────────────────────────────────────────────────
// helpers
// ──────────────────────────────────────────────────────────────────────────────
static uint64_t readU64(const uint8_t* p) {
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) { v = (v << 8) | p[i]; }
    return v;
}

static void putU64(pfd::Bytes& out, const uint64_t v) {
    for (int i = 7; i >= 0; --i) { out.push_back(static_cast<uint8_t>(v >> (8 * i))); }
}

template<typename Container>
static void put(pfd::Bytes& out, const Container& c) {
    out.insert(out.end(), c.begin(), c.end());
}

static pfd::Bytes readFile(const std::filesystem::path& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) { throw std::runtime_error("open " + path.string()); }
    return {std::istreambuf_iterator<char>(f), {}};
}

static void writeFile(const std::filesystem::path& path, const pfd::View data) {
    std::ofstream f(path, std::ios::binary);
    f.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
    if (!f) { throw std::runtime_error("write " + path.string()); }
}

/// The 20 byte key made from a 16 byte Secure File ID.
static pfd::Hash createKeyFromSecureID(const std::array<uint8_t, 16>& secureID) {
    pfd::Hash key{};
    size_t j = 0;
    for (size_t i = 0; i < key.size(); ++i) {
        switch (i) {
            case 1: key[i] = 11; break;
            case 2: key[i] = 15; break;
            case 5: key[i] = 14; break;
            case 8: key[i] = 10; break;
            default: key[i] = secureID[j++]; break;
        }
    }
    return key;
}

/// What a protected file's block is xored with: its number, as a big endian u64 and 8 zeros, encrypted.
static pfd::Block blockMask(const pfd::Aes128& aes, const uint64_t index) {
    pfd::Block counter{};
    for (int i = 0; i < 8; ++i) { counter[i] = static_cast<uint8_t>(index >> (56 - 8 * i)); }
    return aes.encrypt(counter);
}


// ──────────────────────────────────────────────────────────────────────────────
// entries
// ──────────────────────────────────────────────────────────────────────────────
pfd::Bytes ParamPFD::Entry::raw() const {
    Bytes out;
    putU64(out, next);
    put(out, name);
    out.resize(8 + NAME_SIZE, 0);
    put(out, pad0);
    put(out, encKey);
    for (const auto& h: hashes) { put(out, h); }
    put(out, pad1);
    putU64(out, size);
    return out;
}

pfd::Bytes ParamPFD::Entry::hashData() const {
    Bytes out = raw();
    out.erase(out.begin() + 8 + NAME_SIZE, out.begin() + 8 + NAME_SIZE + pad0.size());
    out.erase(out.begin(), out.begin() + 8);
    return out;
}

const ParamPFD::Entry* ParamPFD::find(const std::string& name) const {
    const auto it = std::ranges::find(m_entries, name, &Entry::name);
    return it == m_entries.end() ? nullptr : &*it;
}

const ParamPFD::Entry& ParamPFD::get(const std::string& name) const {
    const Entry* e = find(name);
    if (e == nullptr) { throw std::runtime_error("PARAM.PFD has no entry for " + name); }
    return *e;
}

ParamPFD::Entry& ParamPFD::get(const std::string& name) {
    return const_cast<Entry&>(std::as_const(*this).get(name));
}


// ──────────────────────────────────────────────────────────────────────────────
// making and loading
// ──────────────────────────────────────────────────────────────────────────────
ParamPFD::ParamPFD(const std::string& filepath) { load(readFile(filepath)); }
ParamPFD::ParamPFD(const View buf) { load(buf); }
ParamPFD::ParamPFD(std::istream& input) {
    load(Bytes{std::istreambuf_iterator<char>(input), {}});
}

ParamPFD ParamPFD::create(const std::vector<std::string>& names) {
    std::random_device device;
    auto randomize = [&](auto& bytes) {
        for (auto& b: bytes) { b = static_cast<uint8_t>(device()); }
    };

    ParamPFD out;
    out.m_version = 4;
    out.m_capacity = DEFAULT_CAPACITY;
    out.m_reserved = DEFAULT_RESERVED;
    out.m_xTable.assign(out.m_capacity, out.m_reserved);
    out.m_yTable.resize(out.m_capacity);
    out.m_headerPad = {0x79, 0x9D, 0x3F, 0xE1};
    randomize(out.m_headerIV);
    randomize(out.m_hashKey);

    if (names.size() > out.m_reserved) { throw std::runtime_error("too many files for a PARAM.PFD"); }
    for (const auto& name: names) {
        if (name.size() >= NAME_SIZE) { throw std::runtime_error("file name too long for a PARAM.PFD: " + name); }
        Entry e;
        e.name = name;
        randomize(e.encKey); // a random key encrypted is as random as one that is not
        uint64_t& head = out.m_xTable[out.bucketOf(name)];
        e.next = head;
        head = out.m_entries.size();
        out.m_entries.push_back(std::move(e));
    }
    return out;
}

void ParamPFD::load(const View buf) {
    if (buf.size() != PFD_SIZE || readU64(buf.data()) != PFD_MAGIC) {
        throw std::runtime_error("not a PARAM.PFD");
    }
    const uint8_t* p = buf.data();
    m_version = readU64(p + 8);
    if (m_version != 3 && m_version != 4) { throw std::runtime_error("unknown PARAM.PFD version"); }
    std::memcpy(m_headerIV.data(), p + 16, 16);

    const Bytes header = pfd::Aes128(SYSCON_KEY).decryptCBC(buf.subspan(32, 64), m_headerIV);
    std::memcpy(m_bottomHash.data(), header.data(), 20);
    std::memcpy(m_topHash.data(), header.data() + 20, 20);
    std::memcpy(m_hashKey.data(), header.data() + 40, 20);
    std::memcpy(m_headerPad.data(), header.data() + 60, 4);

    m_capacity = readU64(p + HEADER_SIZE);
    m_reserved = readU64(p + HEADER_SIZE + 8);
    const uint64_t used = readU64(p + HEADER_SIZE + 16);
    if (m_capacity == 0 || m_capacity > PFD_SIZE || m_reserved > PFD_SIZE || used > m_reserved ||
        HEADER_SIZE + 24 + m_capacity * 28 + m_reserved * ENTRY_SIZE > PFD_SIZE) {
        throw std::runtime_error("the tables of PARAM.PFD do not fit in it");
    }

    size_t off = HEADER_SIZE + 24;
    m_xTable.resize(m_capacity);
    for (auto& v: m_xTable) {
        v = readU64(p + off);
        off += 8;
    }

    m_entries.resize(used);
    for (size_t i = 0; i < used; ++i) {
        Entry& e = m_entries[i];
        const uint8_t* q = p + off + i * ENTRY_SIZE;
        e.next = readU64(q);
        const char* name = reinterpret_cast<const char*>(q + 8);
        e.name.assign(name, std::find(name, name + NAME_SIZE, '\0'));
        std::memcpy(e.pad0.data(), q + 73, 7);
        std::memcpy(e.encKey.data(), q + 80, 64);
        for (size_t h = 0; h < 4; ++h) { std::memcpy(e.hashes[h].data(), q + 144 + 20 * h, 20); }
        std::memcpy(e.pad1.data(), q + 224, 40);
        e.size = readU64(q + 264);
    }
    off += m_reserved * ENTRY_SIZE;

    m_yTable.resize(m_capacity);
    for (auto& y: m_yTable) {
        std::memcpy(y.data(), p + off, 20);
        off += 20;
    }
}


// ──────────────────────────────────────────────────────────────────────────────
// hashes
// ──────────────────────────────────────────────────────────────────────────────
pfd::Hash ParamPFD::realKey() const {
    return m_version == 4 ? pfd::hmacSha1(KEYGEN_KEY, m_hashKey) : m_hashKey;
}

/// The name's case matters: "PARAM.SFO" and "param.sfo" are in different buckets.
uint64_t ParamPFD::bucketOf(const std::string& name) const {
    uint64_t h = 0;
    for (const char c: name) { h = h * 31 + static_cast<uint8_t>(c); }
    return h % m_capacity;
}

/// Covers every entry of the bucket. A bucket with none has the hash of nothing.
pfd::Hash ParamPFD::bucketHash(const size_t bucket) const {
    Bytes data;
    size_t steps = 0;
    for (uint64_t i = m_xTable[bucket]; i < m_entries.size() && steps < m_entries.size(); i = m_entries[i].next) {
        put(data, m_entries[i].hashData());
        ++steps;
    }
    return pfd::hmacSha1(realKey(), data);
}

pfd::Bytes ParamPFD::tableBytes() const {
    Bytes out;
    putU64(out, m_capacity);
    putU64(out, m_reserved);
    putU64(out, m_entries.size());
    for (const uint64_t v: m_xTable) { putU64(out, v); }
    return out;
}

pfd::Hash ParamPFD::topHash() const { return pfd::hmacSha1(realKey(), tableBytes()); }

pfd::Hash ParamPFD::bottomHash() const {
    Bytes data;
    for (const auto& y: m_yTable) { put(data, y); }
    return pfd::hmacSha1(realKey(), data);
}

std::array<pfd::Hash, 4> ParamPFD::fileHashes(const std::string& name, const View onDisk) const {
    if (name == PARAM_SFO) {
        return {pfd::hmacSha1(SAVEGAME_PARAM_SFO_KEY, onDisk),
                pfd::hmacSha1(consoleID, onDisk),
                pfd::hmacSha1(DISC_HASH_KEY, onDisk),
                pfd::hmacSha1(AUTHENTICATION_ID, onDisk)};
    }
    return {pfd::hmacSha1(createKeyFromSecureID(secureID), onDisk), Hash{}, Hash{}, Hash{}};
}

void ParamPFD::sign(const std::string& name, const View onDisk) {
    Entry& e = get(name);
    auto hashes = fileHashes(name, onDisk);
    // without the console's ID, a hash made with it can only be kept, and only if the file did not change
    if (name == PARAM_SFO && consoleID.empty() && e.hashes[0] == hashes[0]) { hashes[1] = e.hashes[1]; }
    e.hashes = hashes;
    if (name == PARAM_SFO) { e.size = onDisk.size(); } // `encrypt` sets the size of the others
}


// ──────────────────────────────────────────────────────────────────────────────
// protected files
// ──────────────────────────────────────────────────────────────────────────────
pfd::Block ParamPFD::entryKeyIV() const {
    const Hash key = createKeyFromSecureID(secureID);
    pfd::Block iv{};
    std::memcpy(iv.data(), key.data(), iv.size());
    return iv;
}

/// A file's key is the first 16 bytes of its entry's decrypted key.
pfd::Aes128 ParamPFD::fileCipher(const Entry& e) const {
    const Bytes key = pfd::Aes128(SYSCON_KEY).decryptCBC(e.encKey, entryKeyIV());
    pfd::Block k{};
    std::memcpy(k.data(), key.data(), k.size());
    return pfd::Aes128(k);
}

pfd::Bytes ParamPFD::encrypt(const std::string& name, const View plain) {
    Entry& e = get(name);
    const pfd::Aes128 aes = fileCipher(e);
    Bytes out(plain.begin(), plain.end());
    out.resize((plain.size() + 15) / 16 * 16, 0);
    for (size_t p = 0; p < out.size(); p += 16) {
        pfd::Block b = blockMask(aes, p / 16);
        for (size_t i = 0; i < 16; ++i) { b[i] ^= out[p + i]; }
        b = aes.encrypt(b);
        std::memcpy(&out[p], b.data(), 16);
    }
    e.size = plain.size();
    return out;
}

pfd::Bytes ParamPFD::decrypt(const std::string& name, const View cipher) const {
    const Entry& e = get(name);
    if (cipher.size() % 16 != 0 || e.size > cipher.size()) {
        throw std::runtime_error(name + " does not have the size PARAM.PFD says");
    }
    const pfd::Aes128 aes = fileCipher(e);
    Bytes out(cipher.size());
    for (size_t p = 0; p < out.size(); p += 16) {
        pfd::Block b;
        std::memcpy(b.data(), &cipher[p], 16);
        b = aes.decrypt(b);
        const pfd::Block mask = blockMask(aes, p / 16);
        for (size_t i = 0; i < 16; ++i) { out[p + i] = b[i] ^ mask[i]; }
    }
    out.resize(e.size);
    return out;
}


// ──────────────────────────────────────────────────────────────────────────────
// writing
// ──────────────────────────────────────────────────────────────────────────────
pfd::Bytes ParamPFD::serialize() {
    for (size_t b = 0; b < m_capacity; ++b) { m_yTable[b] = bucketHash(b); }
    m_bottomHash = bottomHash();
    m_topHash = topHash();

    Bytes header;
    put(header, m_bottomHash);
    put(header, m_topHash);
    put(header, m_hashKey);
    put(header, m_headerPad);

    Bytes out;
    out.reserve(PFD_SIZE);
    putU64(out, PFD_MAGIC);
    putU64(out, m_version);
    put(out, m_headerIV);
    put(out, pfd::Aes128(SYSCON_KEY).encryptCBC(header, m_headerIV));
    put(out, tableBytes());
    for (const auto& e: m_entries) { put(out, e.raw()); }
    out.resize(out.size() + (m_reserved - m_entries.size()) * ENTRY_SIZE, 0);
    for (const auto& y: m_yTable) { put(out, y); }
    out.resize(PFD_SIZE, 0);
    return out;
}


// ──────────────────────────────────────────────────────────────────────────────
// a save folder
// ──────────────────────────────────────────────────────────────────────────────
bool ParamPFD::decryptFile(const std::string& root, const std::string& name, Bytes& out) const {
    const auto path = std::filesystem::path(root) / name;
    if (find(name) == nullptr || !std::filesystem::exists(path)) { return false; }
    out = decrypt(name, readFile(path));
    return true;
}

bool ParamPFD::encryptFile(const std::string& root, const std::string& name, const View plain) {
    if (find(name) == nullptr) { return false; }
    writeFile(std::filesystem::path(root) / name, encrypt(name, plain));
    return true;
}

int ParamPFD::decryptAll(const std::string& root) const {
    int count = 0;
    for (const auto& e: m_entries) {
        Bytes out;
        if (e.name != PARAM_SFO && decryptFile(root, e.name, out)) {
            writeFile(std::filesystem::path(root) / e.name, out);
            ++count;
        }
    }
    return count;
}

int ParamPFD::encryptAll(const std::string& root) {
    int count = 0;
    for (const auto& e: m_entries) {
        if (e.name == PARAM_SFO) { continue; }
        if (encryptFile(root, e.name, readFile(std::filesystem::path(root) / e.name))) { ++count; }
    }
    return count;
}

/// Checks the save, or with `fix` stores the right hashes. Nothing is written to disk.
bool ParamPFD::validateAll(const std::string& root, const bool fix) {
    for (const auto& e: m_entries) {
        const Bytes data = readFile(std::filesystem::path(root) / e.name);
        if (fix) {
            sign(e.name, data);
            continue;
        }
        auto expected = fileHashes(e.name, data);
        // it cannot be checked without the console's ID
        if (e.name == PARAM_SFO && consoleID.empty()) { expected[1] = e.hashes[1]; }
        if (e.hashes != expected) { return false; }
    }
    for (size_t b = 0; b < m_capacity; ++b) {
        const Hash h = bucketHash(b);
        if (!fix && h != m_yTable[b]) { return false; }
        m_yTable[b] = h;
    }
    if (!fix) { return m_bottomHash == bottomHash() && m_topHash == topHash(); }
    m_bottomHash = bottomHash();
    m_topHash = topHash();
    return true;
}

bool ParamPFD::rebuild(const std::string& root, const bool encrypt) {
    if (encrypt) { encryptAll(root); }
    if (!validateAll(root, true)) { return false; }
    writeFile(std::filesystem::path(root) / "PARAM.PFD", serialize());
    return true;
}
