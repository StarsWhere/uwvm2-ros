/*************************************************************
 * UlteSoft WebAssembly Virtual Machine (Version 2)          *
 * Copyright (c) 2025-present UlteSoft. All rights reserved. *
 * Licensed under the APL-2.0 License (see LICENSE file).    *
 *************************************************************/
#pragma once

#ifndef UWVM_MODULE
# include <array>
# include <atomic>
# include <cerrno>
# include <cstddef>
# include <cstdint>
# include <cstdio>
# include <cstring>
# include <limits>
# include <memory>
# include <new>
# include <string_view>
# include <utility>
# if defined(__linux__)
#  include <fcntl.h>
#  include <sys/mman.h>
#  include <sys/stat.h>
#  include <sys/statfs.h>
#  include <sys/sysmacros.h>
#  include <unistd.h>
#  if defined(UWVM_RUNTIME_LLVM_JIT_CACHE_USE_OPENSSL_ED25519)
#   include <openssl/evp.h>
#  endif
# endif
# include <fast_io_crypto.h>
# include "runtime_image_anchor.h"
#endif
#ifndef UWVM_MODULE_EXPORT
# define UWVM_MODULE_EXPORT
#endif

#if defined(__linux__) && (defined(__GNUC__) || defined(__clang__))
# pragma GCC visibility push(hidden)
#endif

UWVM_MODULE_EXPORT namespace uwvm2::runtime::llvm_jit_cache::self_executable
{
    using digest_type = ::std::array<::std::byte, 32uz>;

#if defined(__linux__)
    // These descriptors are never reconstructed from a pathname after capture.
    // No close retry: Linux may already have released/reused an fd after EINTR.
    struct owned_fd
    {
        int value{-1};
        owned_fd() noexcept = default;
        explicit owned_fd(int fd) noexcept : value{fd} {}
        owned_fd(owned_fd const&) = delete;
        owned_fd& operator=(owned_fd const&) = delete;
        owned_fd(owned_fd&& other) noexcept : value{::std::exchange(other.value, -1)} {}
        owned_fd& operator=(owned_fd&& other) noexcept
        {
            if(this != ::std::addressof(other))
            {
                if(value >= 0) { ::close(value); }
                value = ::std::exchange(other.value, -1);
            }
            return *this;
        }
        ~owned_fd() { if(value >= 0) { ::close(value); } }
        [[nodiscard]] explicit operator bool() const noexcept { return value >= 0; }
    };

    [[nodiscard]] inline bool same_content_identity(struct ::stat const& a, struct ::stat const& b) noexcept
    {
        // rename/unlink can change ctime and nlink without changing executable
        // bytes. Linux's executing-image write denial protects this real exe
        // object; do not reopen its new pathname or require nlink > 0.
        return S_ISREG(a.st_mode) && S_ISREG(b.st_mode) && a.st_dev == b.st_dev && a.st_ino == b.st_ino &&
               a.st_size == b.st_size && a.st_mtim.tv_sec == b.st_mtim.tv_sec && a.st_mtim.tv_nsec == b.st_mtim.tv_nsec &&
               a.st_uid == b.st_uid && a.st_gid == b.st_gid && a.st_mode == b.st_mode;
    }

    // Only the actual Runtime TU's non-interposable code address can establish
    // that this runtime lives in the executable being hashed. A cache helper or
    // arbitrary host symbol would not cover an independently updated DSO.
    class identity_state;
# if defined(__GNUC__) || defined(__clang__)
    [[gnu::visibility("hidden"), gnu::noinline]] inline identity_state& state() noexcept;
# else
    inline identity_state& state() noexcept;
# endif

    struct image_mapping_range
    {
        ::std::uintptr_t begin{};
        ::std::uintptr_t end{};
    };

    struct authenticated_image_layout
    {
        ::std::uintptr_t anchor{};
        ::std::array<image_mapping_range, 32uz> ranges{};
        ::std::size_t count{};

        [[nodiscard]] constexpr bool contains(::std::uintptr_t addr) const noexcept
        {
            if(addr == 0u) { return false; }
            for(::std::size_t i{}; i != count; ++i)
            {
                if(ranges[i].begin <= addr && addr < ranges[i].end) { return true; }
            }
            return false;
        }
    };

    [[nodiscard]] inline ::std::uintptr_t anchor_address() noexcept
    {
# if !defined(__GNUC__) && !defined(__clang__)
        return 0u;
# else
        if(::uwvm2_runtime_cache_image_anchor == nullptr) { return 0u; }
        return reinterpret_cast<::std::uintptr_t>(&::uwvm2_runtime_cache_image_anchor);
# endif
    }

    [[nodiscard]] inline bool scan_main_image_mappings(int proc_fd,
                                                       struct ::stat const& image,
                                                       image_mapping_range* out_ranges,
                                                       ::std::size_t cap,
                                                       ::std::size_t& out_count) noexcept
    {
        out_count = 0uz;
# if !defined(__GNUC__) && !defined(__clang__)
        (void)proc_fd;
        (void)image;
        (void)out_ranges;
        (void)cap;
        return false;
# else
        auto const address{anchor_address()};
        if(address == 0u) { return false; }
        owned_fd maps{::openat(proc_fd, "maps", O_RDONLY | O_CLOEXEC | O_NOFOLLOW)};
        if(!maps) { return false; }
        char line[1024]{};
        ::std::size_t used{};
        ::std::size_t total{};
        char buffer[4096]{};
        bool anchor_ok{};
        auto const img_ino{static_cast<unsigned long long>(image.st_ino)};
        auto const img_major{static_cast<unsigned>(::major(image.st_dev))};
        auto const img_minor{static_cast<unsigned>(::minor(image.st_dev))};
        for(;;)
        {
            auto const count{::read(maps.value, buffer, sizeof(buffer))};
            if(count < 0) { if(errno == EINTR) { continue; } return false; }
            if(count == 0) { return anchor_ok && used == 0uz; }
            if(total > 16uz * 1024uz * 1024uz - static_cast<::std::size_t>(count)) { return false; }
            total += static_cast<::std::size_t>(count);
            for(::std::size_t i{}; i != static_cast<::std::size_t>(count); ++i)
            {
                if(buffer[i] != '\n')
                {
                    if(used == sizeof(line) - 1uz) { return false; }
                    line[used++] = buffer[i];
                    continue;
                }
                line[used] = 0;
                unsigned long long start{}, end{}, offset{}, inode{};
                unsigned device_major{}, device_minor{};
                char perms[5]{};
                if(::std::sscanf(line, "%llx-%llx %4s %llx %x:%x %llu", &start, &end, perms, &offset,
                                 &device_major, &device_minor, &inode) != 7) { return false; }
                bool const same_file{inode == img_ino && device_major == img_major && device_minor == img_minor};
                if(start <= address && address < end)
                {
                    if(perms[2] != 'x' || !same_file) { return false; }
                    anchor_ok = true;
                    if(out_ranges == nullptr || cap == 0uz) { return true; }
                }
                if(same_file && out_ranges != nullptr && out_count < cap && start < end)
                {
                    out_ranges[out_count++] = {static_cast<::std::uintptr_t>(start), static_cast<::std::uintptr_t>(end)};
                }
                used = 0uz;
            }
        }
# endif
    }

    [[nodiscard]] inline bool anchor_is_main_image(int proc_fd, struct ::stat const& image) noexcept
    {
        ::std::size_t ignored{};
        return scan_main_image_mappings(proc_fd, image, nullptr, 0uz, ignored);
    }

    class identity_state final
    {
        friend identity_state& state() noexcept;
        owned_fd image{};
        struct ::stat captured{};
        digest_type digest{};
        ::std::array<image_mapping_range, 32uz> main_image_ranges_{};
        ::std::size_t main_image_range_count_{};
        bool initialized{};
        ::std::atomic_bool invalidated{};

        identity_state() noexcept
        {
            if(::getuid() != ::geteuid() || ::getgid() != ::getegid()) { return; }
            owned_fd proc{::open("/proc/self", O_RDONLY | O_DIRECTORY | O_CLOEXEC)};
            if(!proc) { return; }
            struct ::statfs proc_type{};
            // Authenticate the kernel procfs directory before following its one
            // intentional magic symlink, exe. Arbitrary path aliases are unused.
            if(::fstatfs(proc.value, &proc_type) != 0 || proc_type.f_type != 0x9fa0 /* PROC_SUPER_MAGIC */) { return; }
            owned_fd candidate{::openat(proc.value, "exe", O_RDONLY | O_CLOEXEC)};
            if(!candidate || ::fstat(candidate.value, &captured) != 0 || !S_ISREG(captured.st_mode) || captured.st_size <= 0 ||
               static_cast<::std::uintmax_t>(captured.st_size) > (1ull << 34u) ||
               !scan_main_image_mappings(proc.value, captured, main_image_ranges_.data(), main_image_ranges_.size(), main_image_range_count_)) { return; }

# if defined(UWVM_RUNTIME_LLVM_JIT_CACHE_USE_OPENSSL_ED25519)
            // The signed-cache build already owns OpenSSL. Its SHA-256
            // implementation selects the supported CPU acceleration at runtime.
            // Hash the same complete, authenticated executable descriptor; an
            // EVP failure denies cache admission and never weakens the identity.
            ::std::unique_ptr<::EVP_MD_CTX, decltype(&::EVP_MD_CTX_free)> hash{
                ::EVP_MD_CTX_new(), &::EVP_MD_CTX_free};
            if(!hash || ::EVP_DigestInit_ex(hash.get(), ::EVP_sha256(), nullptr) != 1) { return; }
# else
            // Standalone identity readers may be built without the signed cache.
            ::fast_io::sha256_context hash{};
# endif
            struct mapped_region
            {
                void* addr{MAP_FAILED};
                ::std::size_t size{};
                ~mapped_region()
                {
                    if(addr != MAP_FAILED && size != 0uz) { ::munmap(addr, size); }
                }
            };
            bool used_mmap{};
            auto const file_size_u{static_cast<::std::uintmax_t>(captured.st_size)};
            if(file_size_u <= static_cast<::std::uintmax_t>((::std::numeric_limits<::std::size_t>::max)()))
            {
                auto const map_size{static_cast<::std::size_t>(file_size_u)};
                mapped_region region{::mmap(nullptr, map_size, PROT_READ, MAP_PRIVATE, candidate.value, 0), map_size};
                if(region.addr != MAP_FAILED)
                {
# ifdef POSIX_MADV_SEQUENTIAL
                    static_cast<void>(::posix_madvise(region.addr, map_size, POSIX_MADV_SEQUENTIAL));
# endif
                    auto const* const ptr{static_cast<::std::byte const*>(region.addr)};
                    constexpr ::std::size_t kHashChunkBytes{64uz * 1024uz * 1024uz};
                    ::std::size_t hashed{};
                    while(hashed != map_size)
                    {
                        auto const remaining{map_size - hashed};
                        auto const amount{remaining > kHashChunkBytes ? kHashChunkBytes : remaining};
# if defined(UWVM_RUNTIME_LLVM_JIT_CACHE_USE_OPENSSL_ED25519)
                        if(::EVP_DigestUpdate(hash.get(), ptr + hashed, amount) != 1) { return; }
# else
                        hash.update(ptr + hashed, ptr + hashed + amount);
# endif
                        hashed += amount;
                    }
                    used_mmap = true;
                }
            }
            if(!used_mmap)
            {
                constexpr ::std::size_t kPreferredChunkBytes{262144uz};
                ::std::byte fallback_bytes[4096]{};
                ::std::unique_ptr<::std::byte[]> heap_bytes{new(::std::nothrow) ::std::byte[kPreferredChunkBytes]};
                ::std::byte* const chunk_ptr{heap_bytes ? heap_bytes.get() : fallback_bytes};
                ::std::size_t const chunk_cap{heap_bytes ? kPreferredChunkBytes : sizeof(fallback_bytes)};
                ::off_t offset{};
                while(offset != captured.st_size)
                {
                    auto remaining{static_cast<::std::uintmax_t>(captured.st_size - offset)};
                    auto const amount{remaining > chunk_cap ? chunk_cap : static_cast<::std::size_t>(remaining)};
                    auto const count{::pread(candidate.value, chunk_ptr, amount, offset)};
                    if(count < 0) { if(errno == EINTR) { continue; } return; }
                    if(count == 0) { return; }
# if defined(UWVM_RUNTIME_LLVM_JIT_CACHE_USE_OPENSSL_ED25519)
                    if(::EVP_DigestUpdate(hash.get(), chunk_ptr, static_cast<::std::size_t>(count)) != 1) { return; }
# else
                    hash.update(chunk_ptr, chunk_ptr + count);
# endif
                    offset += count;
                }
            }
            struct ::stat after{};
            ::std::byte extra{};
            if(::pread(candidate.value, &extra, 1uz, captured.st_size) != 0 || ::fstat(candidate.value, &after) != 0 ||
               !same_content_identity(captured, after)) { return; }
# if defined(UWVM_RUNTIME_LLVM_JIT_CACHE_USE_OPENSSL_ED25519)
            unsigned int digest_bytes{};
            if(::EVP_DigestFinal_ex(hash.get(), reinterpret_cast<unsigned char*>(digest.data()),
                                    &digest_bytes) != 1 || digest_bytes != digest.size()) { return; }
# else
            hash.do_final();
            hash.digest_to_byte_ptr(digest.data());
# endif
            image = ::std::move(candidate);
            initialized = true;
        }

        [[nodiscard]] bool current() noexcept
        {
            if(!initialized || invalidated.load(::std::memory_order_acquire)) { return false; }
            struct ::stat now{};
            if(::getuid() != ::geteuid() || ::getgid() != ::getegid() || ::fstat(image.value, &now) != 0 ||
               !same_content_identity(captured, now))
            {
                invalidated.store(true, ::std::memory_order_release);
                return false;
            }
            return !invalidated.load(::std::memory_order_acquire);
        }

    public:
        ~identity_state() = default;
        identity_state(identity_state const&) = delete;
        identity_state& operator=(identity_state const&) = delete;
        [[nodiscard]] bool read_current(digest_type& out) noexcept
        {
            if(!current()) { return false; }
            out = digest;
            return true;
        }
        [[nodiscard]] bool read_current_layout(authenticated_image_layout& out) noexcept
        {
            if(!current() || main_image_range_count_ == 0uz) { return false; }
            out.anchor = anchor_address();
            out.ranges = main_image_ranges_;
            out.count = main_image_range_count_;
            return out.anchor != 0u;
        }
    };

# if defined(__GNUC__) || defined(__clang__)
    [[gnu::visibility("hidden"), gnu::noinline]] inline identity_state& state() noexcept
# else
    inline identity_state& state() noexcept
# endif
    {
        // Function-local initialization is the only binary hash in this process.
        // The one retained image fd deliberately lasts until process teardown,
        // even if an embedder instantiated the async writer before first cache
        // use. No static-destructor ordering can close it under a live writer.
        static identity_state* const instance{[]() noexcept
        {
            alignas(identity_state) static ::std::byte storage[sizeof(identity_state)]{};
            return ::new(static_cast<void*>(storage)) identity_state{};
        }()};
        return *instance;
    }
#endif

    [[nodiscard]] inline bool current_digest(digest_type& out) noexcept
    {
#if defined(__linux__)
        return state().read_current(out);
#else
        // A path obtained from GetModuleFileName/GetMappedFileName or a later
        // CreateFile is not proof of the currently mapped main image object.
        // No pathname/constant/version fallback on unsupported platforms.
        (void)out;
        return false;
#endif
    }

    [[nodiscard]] inline bool current_layout(authenticated_image_layout& out) noexcept
    {
#if defined(__linux__)
        return state().read_current_layout(out);
#else
        (void)out;
        return false;
#endif
    }
}

#if defined(__linux__) && (defined(__GNUC__) || defined(__clang__))
# pragma GCC visibility pop
#endif
