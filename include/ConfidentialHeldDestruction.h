#ifndef CONFIDENTIAL_HELD_DESTRUCTION_H
#define CONFIDENTIAL_HELD_DESTRUCTION_H

#include <openssl/evp.h>
#include <array>
#include <algorithm>
#include <cerrno>
#include <ctime>
#include <fcntl.h>
#include <memory>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

namespace confidential_destruction
{
inline bool hex(const std::string& s, unsigned char* out, size_t n)
{
    if (s.size() != n * 2) return false;
    auto digit = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        return -1;
    };
    for (size_t i = 0; i < n; ++i)
    {
        int a = digit(s[2*i]), b = digit(s[2*i+1]);
        if (a < 0 || b < 0) return false;
        out[i] = static_cast<unsigned char>(a*16+b);
    }
    return true;
}

inline bool read_key(std::array<unsigned char,32>& key, const char* filename = "layersentry-confidential-cleanup.pub")
{
    // This key is independent of oneadmin and the restoration signer.
    // A missing key or insecure path disables the destructive RPC.
    int fd = open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return false;
    for (const char* name : {"etc", "one"})
    {
        int next = openat(fd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        close(fd);
        if (next < 0) return false;
        struct stat st{};
        if (fstat(next, &st) != 0 || st.st_uid != 0 || (st.st_mode & 022) != 0)
        { close(next); return false; }
        fd = next;
    }
    int file = openat(fd, filename,
                      O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    close(fd);
    if (file < 0) return false;
    struct stat st{};
    if (fstat(file, &st) != 0 || !S_ISREG(st.st_mode) || st.st_uid != 0 ||
        (st.st_mode & 022) != 0 || st.st_nlink != 1 || (st.st_size != 64 && st.st_size != 65))
    { close(file); return false; }
    std::array<char,66> bytes{};
    size_t pos = 0;
    while (pos < bytes.size())
    {
        ssize_t n = read(file, bytes.data()+pos, bytes.size()-pos);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) { close(file); return false; }
        if (n == 0) break;
        pos += static_cast<size_t>(n);
    }
    close(file);
    if (pos != 64 && !(pos == 65 && bytes[64] == '\n')) return false;
    return hex(std::string(bytes.data(),64),key.data(),key.size()) &&
           std::any_of(key.begin(),key.end(),[](unsigned char c){return c != 0;});
}

inline bool time_value(const std::string& s, long long& v)
{
    if (s.empty() || s.size() > 12 || (s.size() > 1 && s[0] == '0')) return false;
    v = 0;
    for (char c : s)
    {
        if (c < '0' || c > '9') return false;
        v = v*10 + c-'0';
    }
    return v > 0;
}

inline bool verify(int vid, const std::string& binding, const std::string& settlement,
                   const std::string& issued, const std::string& expires,
                   const std::string& signature)
{
#ifdef EVP_PKEY_ED25519
    std::array<unsigned char,32> key{}, proof{};
    std::array<unsigned char,64> sig{};
    long long start=0, end=0;
    const auto now = static_cast<long long>(std::time(nullptr));
    if (vid < 0 || binding.size() != 265 || binding.compare(0,6,"CCRS1:") != 0 ||
        binding.find_first_not_of("CRS0123456789abcdef:") != std::string::npos ||
        !hex(settlement,proof.data(),proof.size()) ||
        !std::any_of(proof.begin(),proof.end(),[](unsigned char c){return c!=0;}) ||
        !time_value(issued,start) || !time_value(expires,end) ||
        start > now || end <= now || end <= start || end-start > 60 ||
        !hex(signature,sig.data(),sig.size()) || !read_key(key)) return false;

    const std::string message = "layersentry/confidential-held-destroy/v1\n" +
        std::to_string(vid)+"\n"+binding+"\n"+settlement+"\n"+issued+"\n"+expires+"\n";
    std::unique_ptr<EVP_PKEY,decltype(&EVP_PKEY_free)> public_key(
        EVP_PKEY_new_raw_public_key(EVP_PKEY_ED25519,nullptr,key.data(),key.size()), EVP_PKEY_free);
    std::unique_ptr<EVP_MD_CTX,decltype(&EVP_MD_CTX_free)> ctx(EVP_MD_CTX_new(),EVP_MD_CTX_free);
    return public_key && ctx &&
        EVP_DigestVerifyInit(ctx.get(),nullptr,nullptr,nullptr,public_key.get()) == 1 &&
        EVP_DigestVerify(ctx.get(),sig.data(),sig.size(),
             reinterpret_cast<const unsigned char*>(message.data()),message.size()) == 1 &&
        end > static_cast<long long>(std::time(nullptr));
#else
    return false;
#endif
}
}
#endif
