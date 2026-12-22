#include "win64/runtime/key_pairs.hpp"
#include "win64/host/darwin/random.hpp"

#include <algorithm>
#include <map>
#include <mutex>

namespace transmute::win64::crypto {
namespace {

void der_length(Bytes& out, std::size_t n) {
    if (n > 0xff) out.insert(out.end(),{0x82,std::uint8_t(n >> 8)});
    else if (n > 0x7f) out.push_back(0x81);
    out.push_back(std::uint8_t(n));
}
void der_integer(Bytes& out, const Number& value) {
    const auto bytes = value.bytes(value.bits()/8+1);
    out.push_back(2);
    der_length(out,bytes.size());
    out.insert(out.end(),bytes.begin(),bytes.end());
}
// MGF1: a stream of hashes over the seed and a counter.
void mask(Hash hash, View seed, std::span<std::uint8_t> data) {
    for (std::uint32_t at = 0, counter = 0; at < data.size(); ++counter) {
        const std::uint8_t number[]{std::uint8_t(counter >> 24),std::uint8_t(counter >> 16),std::uint8_t(counter >> 8),std::uint8_t(counter)};
        for (const auto byte : digest_of(hash,{seed,number})) if (at < data.size()) data[at++] ^= byte;
    }
}
bool same(View a, View b) { // in constant time
    std::uint8_t difference = a.size() != b.size();
    for (std::size_t i = 0; i < std::min(a.size(),b.size()); ++i) difference |= a[i]^b[i];
    return !difference;
}
void fill_random(std::span<std::uint8_t> bytes) { host::random_bytes(std::as_writable_bytes(bytes)); }

} // namespace

bool RsaKey::complete() {
    if (n != p*q || p < Number(3) || q < Number(3)) return false;
    const auto p1 = p-Number(1), q1 = q-Number(1);
    // The exponent of the group is the least common multiple of p-1 and q-1.
    auto a = p1, b = q1;
    while (!b.zero()) { auto r = a%b; a = std::move(b); b = std::move(r); }
    d = inverse(e,p1/a*q1);
    if (d.zero()) return false;
    dp = d%p1;
    dq = d%q1;
    inverse_q = inverse(q,p);
    return true;
}
RsaKey rsa_generate(unsigned bits, std::uint32_t exponent) {
    for (;;) {
        RsaKey key;
        key.e = exponent;
        key.p = random_prime((bits+1)/2);
        key.q = random_prime(bits/2);
        if (key.p == key.q) continue;
        if (key.p < key.q) std::swap(key.p,key.q);
        key.n = key.p*key.q;
        if (key.n.bits() == bits && key.complete()) return key;
    }
}
Bytes rsa_public(const RsaKey& key, View block) { return power(Number::from(block),key.e,key.n).bytes(key.size()); }
Bytes rsa_private(const RsaKey& key, View block) {
    const auto value = Number::from(block);
    // Security.framework blinds the operation; it takes no very small keys.
    if (key.n.bits() >= 1024) {
        Bytes body{2,1,0}, der{0x30};
        for (const auto* part : {&key.n,&key.e,&key.d,&key.p,&key.q,&key.dp,&key.dq,&key.inverse_q}) der_integer(body,*part);
        der_length(der,body.size());
        der.insert(der.end(),body.begin(),body.end());
        auto result = rsa_private(View(der),View(value.bytes(key.size())));
        wipe(body);
        wipe(der);
        if (result) return Number::from(*result).bytes(key.size());
    }
    const auto a = power(value,key.dp,key.p), b = power(value,key.dq,key.q);
    const auto h = (a+key.p-b%key.p)*key.inverse_q%key.p;
    return (b+h*key.q).bytes(key.size());
}

Bytes pad_signature(View value, Hash hash, unsigned size) {
    // The DER start of DigestInfo for each function.
    static const std::map<Hash,Bytes> prefixes{
        {Hash::none,{}},
        {Hash::md2,{0x30,0x20,0x30,0x0c,6,8,0x2a,0x86,0x48,0x86,0xf7,0x0d,2,2,5,0,4,0x10}},
        {Hash::md4,{0x30,0x20,0x30,0x0c,6,8,0x2a,0x86,0x48,0x86,0xf7,0x0d,2,4,5,0,4,0x10}},
        {Hash::md5,{0x30,0x20,0x30,0x0c,6,8,0x2a,0x86,0x48,0x86,0xf7,0x0d,2,5,5,0,4,0x10}},
        {Hash::sha1,{0x30,0x21,0x30,9,6,5,0x2b,0x0e,3,2,0x1a,5,0,4,0x14}},
        {Hash::sha256,{0x30,0x31,0x30,0x0d,6,9,0x60,0x86,0x48,1,0x65,3,4,2,1,5,0,4,0x20}},
        {Hash::sha384,{0x30,0x41,0x30,0x0d,6,9,0x60,0x86,0x48,1,0x65,3,4,2,2,5,0,4,0x30}},
        {Hash::sha512,{0x30,0x51,0x30,0x0d,6,9,0x60,0x86,0x48,1,0x65,3,4,2,3,5,0,4,0x40}}
    };
    const auto& prefix = prefixes.at(hash);
    const auto used = prefix.size()+value.size();
    if (size < used+11) return {};
    Bytes out(size,0xff);
    out[0] = 0;
    out[1] = 1;
    out[size-used-1] = 0;
    std::copy(prefix.begin(),prefix.end(),out.end()-std::ptrdiff_t(used));
    std::copy(value.begin(),value.end(),out.end()-std::ptrdiff_t(value.size()));
    return out;
}
// The encoded message has bits-1 bits, right-aligned in the key's bytes.
Bytes pad_pss(View value, Hash hash, unsigned salt_size, unsigned bits) {
    const unsigned size = (bits+7)/8, used = (bits+6)/8, h = hash_size(hash);
    if (used < h+salt_size+2) return {};
    Bytes salt(salt_size), zeros(8);
    fill_random(salt);
    const auto digest = digest_of(hash,{zeros,value,salt});
    Bytes out(size);
    const auto data = std::span(out).last(used);
    const auto body = data.first(used-h-1);
    body[body.size()-salt_size-1] = 1;
    std::ranges::copy(salt,body.end()-salt_size);
    mask(hash,digest,body);
    body[0] &= 0xff >> (8*used-(bits-1));
    std::ranges::copy(digest,data.begin()+std::ptrdiff_t(body.size()));
    data.back() = 0xbc;
    return out;
}
bool check_pss(View block, View value, Hash hash, unsigned salt_size, unsigned bits) {
    const unsigned size = (bits+7)/8, used = (bits+6)/8, h = hash_size(hash);
    if (block.size() != size || used < h+salt_size+2 || (size != used && block[0])) return false;
    const auto data = block.last(used);
    const unsigned unused = 8*used-(bits-1);
    if (data.back() != 0xbc || data[0] & ~(0xff >> unused)) return false;
    Bytes body(data.begin(),data.end()-h-1);
    const auto digest = data.subspan(body.size(),h);
    mask(hash,digest,body);
    body[0] &= 0xff >> unused;
    const auto start = body.size()-salt_size-1;
    if (std::any_of(body.begin(),body.begin()+std::ptrdiff_t(start),[](auto b) { return b; }) || body[start] != 1) return false;
    const Bytes zeros(8);
    return same(digest,digest_of(hash,{zeros,value,View(body).last(salt_size)}));
}
Bytes pad_encryption(View message, unsigned size) {
    if (size < message.size()+11) return {};
    Bytes out(size);
    out[1] = 2;
    const auto filler = std::span(out).subspan(2,size-message.size()-3);
    fill_random(filler);
    for (auto& b : filler) while (!b) fill_random(std::span(&b,1));
    std::ranges::copy(message,out.end()-std::ptrdiff_t(message.size()));
    return out;
}
std::optional<Bytes> unpad_encryption(View block) {
    if (block.size() < 11 || block[0] || block[1] != 2) return std::nullopt;
    const auto end = std::find(block.begin()+2,block.end(),0);
    if (end == block.end() || end-block.begin() < 10) return std::nullopt;
    return Bytes(end+1,block.end());
}
Bytes pad_oaep(View message, View label, Hash hash, unsigned size) {
    const auto h = hash_size(hash);
    if (size < message.size()+2*h+2) return {};
    Bytes out(size);
    const auto seed = std::span(out).subspan(1,h), data = std::span(out).subspan(1+h);
    fill_random(seed);
    std::ranges::copy(digest_of(hash,{label}),data.begin());
    data[data.size()-message.size()-1] = 1;
    std::ranges::copy(message,data.end()-std::ptrdiff_t(message.size()));
    mask(hash,seed,data);
    mask(hash,data,seed);
    return out;
}
std::optional<Bytes> unpad_oaep(View block, View label, Hash hash) {
    const auto h = hash_size(hash);
    if (block.size() < 2*h+2) return std::nullopt;
    Bytes copy(block.begin(),block.end());
    const auto seed = std::span(copy).subspan(1,h), data = std::span(copy).subspan(1+h);
    mask(hash,data,seed);
    mask(hash,seed,data);
    const bool labelled = same(data.first(h),digest_of(hash,{label}));
    const auto mark = std::find_if(data.begin()+h,data.end(),[](auto b) { return b; });
    if (block[0] || !labelled || mark == data.end() || *mark != 1) return std::nullopt;
    return Bytes(mark+1,data.end());
}

namespace {
struct Reader { // consecutive little-endian fields; empty after an overrun
    View data;
    bool failed{};
    View take(std::size_t n) {
        if (n > data.size()) { failed = true; return {}; }
        const auto part = data.first(n);
        data = data.subspan(n);
        return part;
    }
    std::uint32_t dword() {
        const auto b = take(4);
        return failed ? 0 : b[0]|b[1] << 8|b[2] << 16|std::uint32_t(b[3]) << 24;
    }
    Number number(std::size_t n) {
        const auto b = take(n);
        return Number::from(Bytes(b.rbegin(),b.rend()));
    }
};
Bytes dword(std::uint32_t v) { return {std::uint8_t(v),std::uint8_t(v >> 8),std::uint8_t(v >> 16),std::uint8_t(v >> 24)}; }
Bytes blob_header(bool with_private, unsigned algorithm) {
    return joined({Bytes{std::uint8_t(with_private ? 7 : 6),2,0,0},dword(algorithm)});
}
}
Bytes rsa_blob(const RsaKey& key, bool with_private, unsigned algorithm) {
    const auto n = key.size(), half = (n+1)/2;
    auto out = joined({blob_header(with_private,algorithm),dword(with_private ? 0x32415352 : 0x31415352),dword(n*8),
                       key.e.little(4),key.n.little(n)});
    if (with_private)
        out = joined({out,key.p.little(half),key.q.little(half),key.dp.little(half),key.dq.little(half),
                      key.inverse_q.little(half),key.d.little(n)});
    return out;
}
std::optional<RsaKey> rsa_from_blob(View blob) {
    Reader in{blob};
    const auto header = in.take(8);
    if (in.failed || (header[0] != 6 && header[0] != 7)) return std::nullopt;
    const bool with_private = header[0] == 7;
    if (in.dword() != (with_private ? 0x32415352u : 0x31415352u)) return std::nullopt;
    const auto bits = in.dword(), n = (bits+7)/8, half = (n+1)/2;
    if (!bits || bits > 16384) return std::nullopt;
    RsaKey key;
    Number private_exponent;
    key.e = in.number(4);
    key.n = in.number(n);
    if (with_private) {
        key.p = in.number(half);
        key.q = in.number(half);
        in.take(3*half); // the short exponents follow from the primes
        private_exponent = in.number(n);
    }
    if (in.failed || !key.n.odd() || !key.e.odd() || key.n.bits() < 16 || (with_private && !key.complete())) return std::nullopt;
    // More than one private exponent fits; keep the one that came with the key.
    if (with_private && private_exponent < key.n) {
        const auto product = private_exponent*key.e;
        if (product%(key.p-Number(1)) == Number(1) && product%(key.q-Number(1)) == Number(1)) key.d = private_exponent;
    }
    return key;
}

Number dh_prime(unsigned bits) {
    static std::mutex mutex;
    static std::map<unsigned,Number> known;
    std::lock_guard lock(mutex);
    auto& prime_value = known[bits];
    if (!prime_value.zero()) return prime_value;
    // RFC 2409 and RFC 3526: 2^n - 2^(n-64) - 1 + 2^64 * ([2^(n-130) pi] + k),
    // with the smallest k that makes a safe prime. Pi is 16 atan(1/5) - 4 atan(1/239).
    const unsigned scale = bits+64;
    const auto arctangent = [&](std::uint32_t x) {
        Number one = 1;
        auto term = one.shifted_left(scale)/Number(x), sum = term;
        for (std::uint32_t k = 3; !term.zero(); k += 2) {
            term = term/Number(std::uint64_t(x)*x);
            sum = k%4 == 3 ? sum-term/Number(k) : sum+term/Number(k);
        }
        return sum;
    };
    const auto pi = arctangent(5)*Number(16)-arctangent(239)*Number(4);
    Number one = 1;
    const auto start = one.shifted_left(bits)-one.shifted_left(bits-64)-one+pi.shifted_right(scale-(bits-130)).shifted_left(64);
    std::uint32_t k = bits == 768 ? 149686 : bits == 1024 ? 129093 : bits == 1536 ? 741804 :
                      bits == 2048 ? 124476 : bits == 3072 ? 1690314 : bits == 4096 ? 240904 : 0;
    if (!k) for (;; ++k) {
        const auto value = start+Number(k).shifted_left(64);
        if (prime(value,1) && prime(value.shifted_right(1),1) && prime(value) && prime(value.shifted_right(1))) break;
    }
    return prime_value = start+Number(k).shifted_left(64);
}

DsaKey dsa_generate(unsigned bits, unsigned group_bits) {
    DsaKey key;
    key.size = bits/8;
    key.group = group_bits/8;
    key.q = random_prime(group_bits);
    for (;;) {
        auto value = Number::random(bits);
        value.set_bit(bits-1);
        const auto step = key.q+key.q;
        key.p = value-value%step+Number(1);
        if (key.p.bits() == bits && prime(key.p)) break;
    }
    for (std::uint32_t h = 2;; ++h) {
        key.g = power(Number(h),(key.p-Number(1))/key.q,key.p);
        if (Number(1) < key.g) break;
    }
    key.x = Number::random_below(key.q);
    key.y = power(key.g,key.x,key.p);
    return key;
}
Bytes dsa_blob(const DsaKey& key, bool with_private) {
    auto seed = key.seed;
    std::ranges::reverse(seed);
    if (key.count == ~0u) seed.assign(20,0xff);
    seed.resize(20);
    return joined({blob_header(with_private,dss_algorithm),dword(with_private ? 0x32535344 : 0x31535344),dword(key.size*8),
                   key.p.little(key.size),key.q.little(20),key.g.little(key.size),
                   with_private ? key.x.little(20) : key.y.little(key.size),dword(key.count),seed});
}
std::optional<DsaKey> dsa_from_blob(View blob) {
    Reader in{blob};
    const auto header = in.take(8);
    if (in.failed || (header[0] != 6 && header[0] != 7)) return std::nullopt;
    const bool with_private = header[0] == 7;
    if (in.dword() != (with_private ? 0x32535344u : 0x31535344u)) return std::nullopt;
    const auto bits = in.dword();
    if (bits < 512 || bits > 4096 || bits%64) return std::nullopt;
    DsaKey key;
    key.size = bits/8;
    key.group = 20;
    key.p = in.number(key.size);
    key.q = in.number(20);
    key.g = in.number(key.size);
    if (with_private) key.x = in.number(20);
    else key.y = in.number(key.size);
    key.count = in.dword();
    const auto seed = in.take(20);
    if (in.failed || !key.p.odd() || !key.q.odd()) return std::nullopt;
    if (with_private) key.y = power(key.g,key.x,key.p);
    key.seed.assign(seed.rbegin(),seed.rend());
    return key;
}
namespace {
Number leading(View hash, const DsaKey& key) { return Number::from(hash.first(std::min<std::size_t>(hash.size(),key.group))); }
}
Bytes dsa_sign(const DsaKey& key, View hash) {
    for (;;) {
        const auto k = Number::random_below(key.q);
        const auto r = power(key.g,k,key.p)%key.q;
        const auto s = inverse(k,key.q)*(leading(hash,key)+key.x*r)%key.q;
        if (!r.zero() && !s.zero()) return joined({r.bytes(key.group),s.bytes(key.group)});
    }
}
bool dsa_verify(const DsaKey& key, View hash, View signature) {
    if (signature.size() != 2*key.group) return false;
    const auto r = Number::from(signature.first(key.group)), s = Number::from(signature.last(key.group));
    if (r.zero() || s.zero() || r >= key.q || s >= key.q) return false;
    const auto w = inverse(s,key.q);
    const auto u = leading(hash,key)*w%key.q, v = r*w%key.q;
    return power(key.g,u,key.p)*power(key.y,v,key.p)%key.p%key.q == r;
}

void run_chain(const BlockCipher& cipher, Chain chain, bool encrypt, Bytes& iv, std::span<std::uint8_t> data,
               unsigned feedback) {
    const auto size = cipher.block();
    if (chain == Chain::ecb) { cipher.run(encrypt,data.data(),data.data(),data.size()/size*size); return; }
    if (chain == Chain::cfb) {
        Bytes stream(size);
        for (std::size_t at = 0; at < data.size(); at += feedback) {
            const auto n = std::min<std::size_t>(feedback,data.size()-at);
            cipher.run(true,iv.data(),stream.data(),size);
            std::copy(iv.begin()+feedback,iv.end(),iv.begin());
            auto* next = iv.data()+size-feedback;
            for (std::size_t i = 0; i < n; ++i) {
                const auto in = data[at+i];
                data[at+i] ^= stream[i];
                next[i] = encrypt ? data[at+i] : in;
            }
        }
        return;
    }
    if (encrypt) {
        for (std::size_t at = 0; at+size <= data.size(); at += size) {
            for (unsigned i = 0; i < size; ++i) iv[i] ^= data[at+i];
            cipher.run(true,iv.data(),data.data()+at,size);
            std::copy_n(data.data()+at,size,iv.data());
        }
        return;
    }
    Bytes part(std::min<std::size_t>(data.size(),4096));
    for (std::size_t at = 0; at < data.size(); at += part.size()) {
        const auto n = std::min(part.size(),data.size()-at);
        std::copy_n(data.data()+at,n,part.data());
        cipher.run(false,part.data(),data.data()+at,n);
        for (unsigned i = 0; i < size; ++i) data[at+i] ^= iv[i];
        for (std::size_t i = size; i < n; ++i) data[at+i] ^= part[i-size];
        std::copy_n(part.data()+n-size,size,iv.data());
    }
}

} // namespace transmute::win64::crypto
