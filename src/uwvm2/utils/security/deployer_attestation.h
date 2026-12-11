// Offline deployer->VM launch attestation (`WROSATST` v1).
// Prevents direct VM bypass outside wros-deployer by verifying a sealed
// memfd descriptor inherited across exec, live parent pidfd/credentials,
// no_new_privs, cgroup v2 hard memory ceiling (no swap), and pinned main
// WebAssembly module SHA-256.
#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <span>
#include <string>
#include <string_view>

#if defined(__linux__)
# include <cerrno>
# include <fcntl.h>
# include <linux/memfd.h>
# include <sys/prctl.h>
# include <sys/stat.h>
# include <sys/syscall.h>
# include <unistd.h>
#endif

#if defined(UWVM_WSEA_OPENSSL)
# include <openssl/crypto.h>
# include <openssl/evp.h>
#endif

namespace uwvm2::utils::security::deployer_attestation
{
    inline constexpr ::std::size_t record_size{168u};
    inline constexpr ::std::array<char, 8> record_magic{'W', 'R', 'O', 'S', 'A', 'T', 'S', 'T'};
    inline constexpr ::std::uint32_t record_version{1u};
    inline constexpr ::std::uint32_t flag_require_signed{1u};
    inline constexpr ::std::uint32_t flag_require_cgroup{2u};

    struct parsed_record
    {
        ::std::uint32_t version{};
        ::std::uint32_t flags{};
        ::std::uint32_t deployer_pid{};
        ::std::uint32_t deployer_uid{};
        ::std::uint32_t deployer_gid{};
        ::std::uint32_t reserved0{};
        ::std::uint32_t vm_id_len{};
        ::std::uint32_t reserved1{};
        ::std::array<char, 32> vm_id{};
        ::std::array<::std::uint8_t, 32> manifest_sha256{};
        ::std::array<::std::uint8_t, 32> main_wasm_sha256{};
        ::std::array<::std::uint8_t, 32> runtime_elf_sha256{};

        [[nodiscard]] ::std::string_view vm_id_view() const noexcept
        {
            return ::std::string_view{vm_id.data(), vm_id_len <= vm_id.size() ? vm_id_len : 0u};
        }
    };

    namespace detail
    {
        [[nodiscard]] inline ::std::uint32_t load_u32_le(::std::byte const* p) noexcept
        {
            return static_cast<::std::uint32_t>(::std::to_integer<::std::uint8_t>(p[0])) |
                   (static_cast<::std::uint32_t>(::std::to_integer<::std::uint8_t>(p[1])) << 8u) |
                   (static_cast<::std::uint32_t>(::std::to_integer<::std::uint8_t>(p[2])) << 16u) |
                   (static_cast<::std::uint32_t>(::std::to_integer<::std::uint8_t>(p[3])) << 24u);
        }

        [[nodiscard]] inline bool parse_hex32(::std::string_view hex, ::std::array<::std::uint8_t, 32>& out) noexcept
        {
            if(hex.size() != 64u) { return false; }
            auto nibble = [](char ch) noexcept -> int
            {
                if(ch >= '0' && ch <= '9') { return ch - '0'; }
                if(ch >= 'a' && ch <= 'f') { return ch - 'a' + 10; }
                return -1;
            };
            for(::std::size_t i{}; i < out.size(); ++i)
            {
                int const hi{nibble(hex[2u * i])};
                int const lo{nibble(hex[2u * i + 1u])};
                if(hi < 0 || lo < 0) { return false; }
                out[i] = static_cast<::std::uint8_t>((hi << 4) | lo);
            }
            return true;
        }

        [[nodiscard]] inline bool constant_time_equal(::std::array<::std::uint8_t, 32> const& a,
                                                      ::std::array<::std::uint8_t, 32> const& b) noexcept
        {
#if defined(UWVM_WSEA_OPENSSL)
            return CRYPTO_memcmp(a.data(), b.data(), a.size()) == 0;
#else
            ::std::uint8_t volatile diff{};
            for(::std::size_t i{}; i < a.size(); ++i)
            {
                diff = static_cast<::std::uint8_t>(diff | static_cast<::std::uint8_t>(a[i] ^ b[i]));
            }
            return diff == 0u;
#endif
        }

        [[nodiscard]] inline bool sha256_bytes(::std::byte const* data,
                                               ::std::size_t size,
                                               ::std::array<::std::uint8_t, 32>& out) noexcept
        {
            if(size != 0u && data == nullptr) { return false; }
#if defined(UWVM_WSEA_OPENSSL)
            unsigned int n{};
            unsigned char dummy{};
            void const* ptr{size == 0u ? static_cast<void const*>(&dummy) : static_cast<void const*>(data)};
            return EVP_Digest(ptr, size, out.data(), &n, EVP_sha256(), nullptr) == 1 && n == out.size();
#else
            // Portable FIPS 180-4 SHA-256 fallback for non-OpenSSL host builds/tests.
            static constexpr ::std::array<::std::uint32_t, 64> k{
                0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
                0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
                0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
                0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
                0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
                0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
                0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
                0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u};
            ::std::array<::std::uint32_t, 8> state{
                0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au, 0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u};
            auto rotr = [](::std::uint32_t v, unsigned n) noexcept -> ::std::uint32_t { return (v >> n) | (v << (32u - n)); };
            auto compress = [&](::std::uint8_t const* block) noexcept
            {
                ::std::array<::std::uint32_t, 64> w{};
                for(::std::size_t i{}; i < 16u; ++i)
                {
                    w[i] = (static_cast<::std::uint32_t>(block[4u * i]) << 24u) |
                           (static_cast<::std::uint32_t>(block[4u * i + 1u]) << 16u) |
                           (static_cast<::std::uint32_t>(block[4u * i + 2u]) << 8u) |
                           static_cast<::std::uint32_t>(block[4u * i + 3u]);
                }
                for(::std::size_t i{16u}; i < 64u; ++i)
                {
                    ::std::uint32_t const s0{rotr(w[i - 15u], 7u) ^ rotr(w[i - 15u], 18u) ^ (w[i - 15u] >> 3u)};
                    ::std::uint32_t const s1{rotr(w[i - 2u], 17u) ^ rotr(w[i - 2u], 19u) ^ (w[i - 2u] >> 10u)};
                    w[i] = w[i - 16u] + s0 + w[i - 7u] + s1;
                }
                ::std::uint32_t a{state[0]}, b{state[1]}, c{state[2]}, d{state[3]},
                    e{state[4]}, f{state[5]}, g{state[6]}, h{state[7]};
                for(::std::size_t i{}; i < 64u; ++i)
                {
                    ::std::uint32_t const S1{rotr(e, 6u) ^ rotr(e, 11u) ^ rotr(e, 25u)};
                    ::std::uint32_t const ch{(e & f) ^ ((~e) & g)};
                    ::std::uint32_t const temp1{h + S1 + ch + k[i] + w[i]};
                    ::std::uint32_t const S0{rotr(a, 2u) ^ rotr(a, 13u) ^ rotr(a, 22u)};
                    ::std::uint32_t const maj{(a & b) ^ (a & c) ^ (b & c)};
                    ::std::uint32_t const temp2{S0 + maj};
                    h = g; g = f; f = e; e = d + temp1;
                    d = c; c = b; b = a; a = temp1 + temp2;
                }
                state[0] += a; state[1] += b; state[2] += c; state[3] += d;
                state[4] += e; state[5] += f; state[6] += g; state[7] += h;
            };
            ::std::size_t offset{};
            while(size - offset >= 64u)
            {
                compress(reinterpret_cast<::std::uint8_t const*>(data + offset));
                offset += 64u;
            }
            ::std::array<::std::uint8_t, 128> tail{};
            ::std::size_t const rem{size - offset};
            if(rem != 0u) { ::std::memcpy(tail.data(), data + offset, rem); }
            tail[rem] = 0x80u;
            ::std::size_t const blocks{rem + 1u + 8u <= 64u ? 1u : 2u};
            ::std::uint64_t const bit_len{static_cast<::std::uint64_t>(size) * 8ull};
            ::std::size_t const len_off{blocks * 64u - 8u};
            for(unsigned i{}; i < 8u; ++i)
            {
                tail[len_off + i] = static_cast<::std::uint8_t>(bit_len >> ((7u - i) * 8u));
            }
            compress(tail.data());
            if(blocks == 2u) { compress(tail.data() + 64u); }
            for(::std::size_t i{}; i < 8u; ++i)
            {
                out[4u * i] = static_cast<::std::uint8_t>(state[i] >> 24u);
                out[4u * i + 1u] = static_cast<::std::uint8_t>(state[i] >> 16u);
                out[4u * i + 2u] = static_cast<::std::uint8_t>(state[i] >> 8u);
                out[4u * i + 3u] = static_cast<::std::uint8_t>(state[i]);
            }
            return true;
#endif
        }

#if defined(__linux__)
        inline constexpr unsigned long pidfd_open_nr{
# if defined(SYS_pidfd_open)
            static_cast<unsigned long>(SYS_pidfd_open)
# elif defined(__NR_pidfd_open)
            static_cast<unsigned long>(__NR_pidfd_open)
# else
            434ul
# endif
        };

# ifndef F_GET_SEALS
#  define F_GET_SEALS 1034
# endif
# ifndef F_SEAL_SEAL
#  define F_SEAL_SEAL 0x0001
# endif
# ifndef F_SEAL_SHRINK
#  define F_SEAL_SHRINK 0x0002
# endif
# ifndef F_SEAL_GROW
#  define F_SEAL_GROW 0x0004
# endif
# ifndef F_SEAL_WRITE
#  define F_SEAL_WRITE 0x0008
# endif
# ifndef PR_GET_NO_NEW_PRIVS
#  define PR_GET_NO_NEW_PRIVS 39
# endif

        [[nodiscard]] inline bool read_small_file(char const* path, ::std::string& out, ::std::size_t limit = 8192u) noexcept
        {
            int const fd{::open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW)};
            if(fd < 0) { return false; }
            out.clear();
            ::std::array<char, 512> buf{};
            for(;;)
            {
                ssize_t const n{::read(fd, buf.data(), buf.size())};
                if(n < 0)
                {
                    if(errno == EINTR) { continue; }
                    ::close(fd);
                    return false;
                }
                if(n == 0) { break; }
                if(static_cast<::std::size_t>(n) > limit - out.size())
                {
                    ::close(fd);
                    return false;
                }
                out.append(buf.data(), static_cast<::std::size_t>(n));
            }
            ::close(fd);
            return true;
        }

        [[nodiscard]] inline bool parse_decimal_positive(::std::string_view text, ::std::uint64_t& value) noexcept
        {
            while(!text.empty() && (text.back() == '\n' || text.back() == '\r' || text.back() == ' ')) { text.remove_suffix(1u); }
            if(text.empty() || text == "max") { return false; }
            ::std::uint64_t acc{};
            for(char ch : text)
            {
                if(ch < '0' || ch > '9') { return false; }
                ::std::uint64_t const digit{static_cast<::std::uint64_t>(ch - '0')};
                if(acc > (UINT64_MAX - digit) / 10ull) { return false; }
                acc = acc * 10ull + digit;
            }
            value = acc;
            return value > 0ull;
        }

        [[nodiscard]] inline bool parse_decimal_zero(::std::string_view text) noexcept
        {
            while(!text.empty() && (text.back() == '\n' || text.back() == '\r' || text.back() == ' ')) { text.remove_suffix(1u); }
            return text == "0";
        }

        [[nodiscard]] inline char const* check_cgroup_v2_bounds() noexcept
        {
            struct stat cg_root{};
            if(::stat("/sys/fs/cgroup", &cg_root) != 0 || !S_ISDIR(cg_root.st_mode))
            {
                return nullptr;
            }
            ::std::string proc_cg;
            if(!read_small_file("/proc/self/cgroup", proc_cg, 4096u))
            {
                return "cannot read /proc/self/cgroup for deployer attestation";
            }
            ::std::string_view rel{};
            ::std::size_t pos{};
            while(pos < proc_cg.size())
            {
                ::std::size_t next{proc_cg.find('\n', pos)};
                ::std::string_view line{
                    next == ::std::string::npos ? ::std::string_view{proc_cg}.substr(pos)
                                                : ::std::string_view{proc_cg}.substr(pos, next - pos)};
                if(line.starts_with("0::"))
                {
                    rel = line.substr(3u);
                    break;
                }
                if(next == ::std::string::npos) { break; }
                pos = next + 1u;
            }
            while(!rel.empty() && (rel.back() == '\r' || rel.back() == '\n')) { rel.remove_suffix(1u); }
            if(rel.empty() || rel.front() != '/' || rel.find("..") != ::std::string_view::npos)
            {
                return "cgroup v2 hierarchy unavailable for deployer attestation";
            }
            ::std::string current{"/sys/fs/cgroup"};
            if(rel.size() > 1u) { current.append(rel); }
            bool has_finite_mem_max{};
            bool has_swap_zero{};
            ::std::string content;
            for(;;)
            {
                ::std::string mem_max_path{current};
                mem_max_path += "/memory.max";
                if(read_small_file(mem_max_path.c_str(), content, 128u))
                {
                    ::std::uint64_t val{};
                    if(parse_decimal_positive(content, val)) { has_finite_mem_max = true; }
                }
                ::std::string swap_max_path{current};
                swap_max_path += "/memory.swap.max";
                if(read_small_file(swap_max_path.c_str(), content, 128u))
                {
                    if(parse_decimal_zero(content)) { has_swap_zero = true; }
                }
                if(has_finite_mem_max && has_swap_zero) { return nullptr; }
                if(current == "/sys/fs/cgroup") { break; }
                ::std::size_t const slash{current.rfind('/')};
                if(slash == ::std::string::npos || slash < 14u) { break; }
                current.resize(slash);
            }
            return "deployer attestation requires finite cgroup v2 memory.max and memory.swap.max=0";
        }
#endif
    }  // namespace detail

    [[nodiscard]] inline char const* parse_record(::std::span<::std::byte const> raw, parsed_record& out) noexcept
    {
        if(raw.size() != record_size) { return "attestation record size mismatch"; }
        if(::std::memcmp(raw.data(), record_magic.data(), record_magic.size()) != 0)
        { return "attestation magic header mismatch"; }
        ::std::uint32_t const version{detail::load_u32_le(raw.data() + 8u)};
        ::std::uint32_t const flags{detail::load_u32_le(raw.data() + 12u)};
        ::std::uint32_t const pid{detail::load_u32_le(raw.data() + 16u)};
        ::std::uint32_t const uid{detail::load_u32_le(raw.data() + 20u)};
        ::std::uint32_t const gid{detail::load_u32_le(raw.data() + 24u)};
        ::std::uint32_t const reserved0{detail::load_u32_le(raw.data() + 28u)};
        ::std::uint32_t const vm_id_len{detail::load_u32_le(raw.data() + 32u)};
        ::std::uint32_t const reserved1{detail::load_u32_le(raw.data() + 36u)};
        if(version != record_version) { return "unsupported attestation record version"; }
        if((flags & ~(flag_require_signed | flag_require_cgroup)) != 0u) { return "unsupported attestation flags"; }
        if(pid == 0u) { return "invalid deployer pid in attestation"; }
        if(reserved0 != 0u || reserved1 != 0u) { return "non-zero reserved attestation header"; }
        if(vm_id_len == 0u || vm_id_len > 32u) { return "invalid vm_id length in attestation"; }
        parsed_record next{};
        next.version = version;
        next.flags = flags;
        next.deployer_pid = pid;
        next.deployer_uid = uid;
        next.deployer_gid = gid;
        next.reserved0 = reserved0;
        next.vm_id_len = vm_id_len;
        next.reserved1 = reserved1;
        ::std::memcpy(next.vm_id.data(), raw.data() + 40u, next.vm_id.size());
        for(::std::size_t i{}; i < next.vm_id.size(); ++i)
        {
            unsigned char const c{static_cast<unsigned char>(next.vm_id[i])};
            if(i < vm_id_len)
            {
                if(c < 0x21u || c > 0x7eu) { return "invalid vm_id character in attestation"; }
            }
            else if(c != 0u)
            {
                return "non-zero trailing vm_id padding in attestation";
            }
        }
        ::std::memcpy(next.manifest_sha256.data(), raw.data() + 72u, 32u);
        ::std::memcpy(next.main_wasm_sha256.data(), raw.data() + 104u, 32u);
        ::std::memcpy(next.runtime_elf_sha256.data(), raw.data() + 136u, 32u);
        out = next;
        return nullptr;
    }

    [[nodiscard]] inline char const* verify_live_descriptor(int fd,
                                                            ::std::string_view expected_vm_id,
                                                            ::std::string_view expected_manifest_hex,
                                                            ::std::string_view expected_wasm_hex,
                                                            parsed_record& out) noexcept
    {
#if defined(__linux__)
        if(fd < 3) { return "attestation descriptor must be inherited above stdio"; }
        if(expected_vm_id.empty() || expected_vm_id.size() > 32u) { return "invalid expected vm_id"; }
        ::std::array<::std::uint8_t, 32> expected_manifest{};
        ::std::array<::std::uint8_t, 32> expected_wasm{};
        if(!detail::parse_hex32(expected_manifest_hex, expected_manifest) ||
           !detail::parse_hex32(expected_wasm_hex, expected_wasm))
        {
            return "expected attestation SHA-256 must be 64 lowercase hex characters";
        }
        struct stat st{};
        if(::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) { return "attestation descriptor is not a regular file"; }
        if(st.st_size < 0 || static_cast<::std::uint64_t>(st.st_size) != record_size)
        { return "attestation descriptor size mismatch"; }
        if((st.st_mode & 0777) != 0400) { return "attestation descriptor permissions must be 0400"; }
        if(st.st_uid != ::geteuid()) { return "attestation descriptor owner mismatch"; }
        constexpr int required_seals{F_SEAL_SEAL | F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE};
        int const seals{::fcntl(fd, F_GET_SEALS)};
        if(seals < 0 || (seals & required_seals) != required_seals)
        {
            return "attestation descriptor is not fully sealed memfd";
        }
        ::std::array<::std::byte, record_size> buf{};
        ::std::size_t off{};
        while(off < buf.size())
        {
            ssize_t const n{::pread(fd, buf.data() + off, buf.size() - off, static_cast<off_t>(off))};
            if(n < 0)
            {
                if(errno == EINTR) { continue; }
                return "failed reading sealed attestation descriptor";
            }
            if(n == 0) { return "truncated sealed attestation descriptor"; }
            off += static_cast<::std::size_t>(n);
        }
        ::std::byte extra{};
        for(;;)
        {
            ssize_t const n{::pread(fd, &extra, 1u, static_cast<off_t>(record_size))};
            if(n < 0 && errno == EINTR) { continue; }
            if(n != 0) { return "attestation descriptor has trailing bytes"; }
            break;
        }
        parsed_record parsed{};
        if(char const* err{parse_record(buf, parsed)}) { return err; }
        if(parsed.vm_id_view() != expected_vm_id) { return "attestation vm_id does not match command"; }
        if(!detail::constant_time_equal(parsed.manifest_sha256, expected_manifest))
        { return "attestation manifest SHA-256 mismatch"; }
        if(!detail::constant_time_equal(parsed.main_wasm_sha256, expected_wasm))
        { return "attestation main WebAssembly SHA-256 mismatch"; }
        if(static_cast<::std::uint32_t>(::getppid()) != parsed.deployer_pid)
        { return "attestation deployer PID does not match parent process"; }
        if(static_cast<::std::uint32_t>(::getuid()) != parsed.deployer_uid ||
           static_cast<::std::uint32_t>(::getgid()) != parsed.deployer_gid)
        { return "attestation UID/GID does not match process credentials"; }
        int const pfd{static_cast<int>(::syscall(detail::pidfd_open_nr, static_cast<pid_t>(parsed.deployer_pid), 0u))};
        if(pfd < 0) { return "live deployer parent pidfd unavailable"; }
        ::close(pfd);
        if(::prctl(PR_GET_NO_NEW_PRIVS, 0, 0, 0, 0) != 1)
        { return "deployer attestation requires no_new_privs"; }
        if((parsed.flags & flag_require_cgroup) != 0u)
        {
            if(char const* cg_err{detail::check_cgroup_v2_bounds()}) { return cg_err; }
        }
        out = parsed;
        return nullptr;
#else
        (void)fd;
        (void)expected_vm_id;
        (void)expected_manifest_hex;
        (void)expected_wasm_hex;
        (void)out;
        return "deployer attestation is supported only on Linux";
#endif
    }

    namespace detail
    {
        inline ::std::atomic<bool> require_cli_flag{false};
        inline ::std::mutex state_mutex{};
        inline bool state_attested{false};
        inline parsed_record state_record{};
    }  // namespace detail

    inline void mark_required() noexcept
    {
        detail::require_cli_flag.store(true, ::std::memory_order_release);
    }

    [[nodiscard]] inline bool require_attestation() noexcept
    {
        if(detail::require_cli_flag.load(::std::memory_order_acquire)) { return true; }
        char const* env{::std::getenv("WROS_REQUIRE_DEPLOYER_ATTESTATION")};
        return env != nullptr && ::std::string_view{env} == "1";
    }

    [[nodiscard]] inline bool is_attested() noexcept
    {
        ::std::lock_guard<::std::mutex> const lock{detail::state_mutex};
        return detail::state_attested;
    }

    [[nodiscard]] inline bool requires_signed_modules() noexcept
    {
        ::std::lock_guard<::std::mutex> const lock{detail::state_mutex};
        return detail::state_attested && (detail::state_record.flags & flag_require_signed) != 0u;
    }

    [[nodiscard]] inline char const* configure_live_attestation(::std::string_view expected_vm_id,
                                                                 int fd,
                                                                 ::std::string_view expected_manifest_hex,
                                                                 ::std::string_view expected_wasm_hex) noexcept
    {
        ::std::lock_guard<::std::mutex> const lock{detail::state_mutex};
        if(detail::state_attested) { return "duplicate deployer attestation configuration"; }
        parsed_record rec{};
        if(char const* err{verify_live_descriptor(fd, expected_vm_id, expected_manifest_hex, expected_wasm_hex, rec)})
        {
            return err;
        }
        detail::state_record = rec;
        detail::state_attested = true;
        return nullptr;
    }

    [[nodiscard]] inline char const* check_required_before_load() noexcept
    {
        if(!require_attestation()) { return nullptr; }
        ::std::lock_guard<::std::mutex> const lock{detail::state_mutex};
        if(!detail::state_attested)
        {
            return "live deployer attestation required (refusing direct execution outside wros-deployer)";
        }
        return nullptr;
    }

    [[nodiscard]] inline char const* verify_loaded_main_module(::std::byte const* bytes, ::std::size_t size) noexcept
    {
        parsed_record rec{};
        bool attested{};
        {
            ::std::lock_guard<::std::mutex> const lock{detail::state_mutex};
            attested = detail::state_attested;
            rec = detail::state_record;
        }
        if(!attested)
        {
            return require_attestation()
                       ? "missing live deployer attestation before main module execution"
                       : nullptr;
        }
        ::std::array<::std::uint8_t, 32> actual{};
        if(!detail::sha256_bytes(bytes, size, actual))
        {
            return "cannot compute SHA-256 of loaded main WebAssembly module";
        }
        if(!detail::constant_time_equal(actual, rec.main_wasm_sha256))
        {
            return "loaded main WebAssembly module SHA-256 does not match deployer attestation";
        }
        return nullptr;
    }
}  // namespace uwvm2::utils::security::deployer_attestation
