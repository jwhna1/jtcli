#pragma once

// SecretString — 用户密码 / API key 这类敏感字符串的强类型包装。
// Author: 曾能混 <jwhna1@gmail.com>
//
// 关键属性:
//   - 析构时把 buffer 写 0 (volatile fill,防编译器优化掉)
//   - 没有 operator<< / to_string,从根上拒绝意外打日志
//   - 没有隐式 cast 到 std::string,强制调 reveal() 显式取
//   - reveal() 返回 const std::string& 仅供短暂使用 — 拿到的人有责任
//     不二次 copy / 不放入 logger / 不写文件
//
// 这只是工程纪律,不是密码学防护:进程内存 dump 仍能取到值。但能挡掉
// 99% 的人为失误(随手 LOG_INFO("password=" + pwd) 这种)。

#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>
#include <utility>

namespace jtcli::deploy {

class SecretString {
public:
    SecretString() = default;
    explicit SecretString(std::string s) : data_{std::move(s)} {}
    explicit SecretString(std::string_view s) : data_{s} {}

    // 移动 OK,拷贝禁掉 — 减少 secret 在内存中的副本数。
    SecretString(SecretString&& other) noexcept : data_{std::move(other.data_)} {
        other.zero();
    }
    SecretString& operator=(SecretString&& other) noexcept {
        if (this != &other) {
            zero();
            data_ = std::move(other.data_);
            other.zero();
        }
        return *this;
    }
    SecretString(const SecretString&) = delete;
    SecretString& operator=(const SecretString&) = delete;

    ~SecretString() { zero(); }

    [[nodiscard]] bool empty() const noexcept { return data_.empty(); }
    [[nodiscard]] std::size_t size() const noexcept { return data_.size(); }

    // 唯一获取明文的入口。命名故意冗长,grep "reveal" 能审计所有取值点。
    [[nodiscard]] const std::string& reveal() const noexcept { return data_; }

    // 主动清空(用于成功提交后立即清表单字段缓存)。
    void clear() noexcept { zero(); }

private:
    void zero() noexcept {
        // volatile-pointer fill,防优化器把 "马上要释放的内存写 0" 削掉。
        // C++ 没有 secure_zero 标准函数,这是常见的 portable workaround。
        if (!data_.empty()) {
            volatile char* p = const_cast<volatile char*>(data_.data());
            for (std::size_t i = 0; i < data_.size(); ++i) p[i] = 0;
        }
        data_.clear();
        data_.shrink_to_fit();
    }

    std::string data_;
};

}  // namespace jtcli::deploy
