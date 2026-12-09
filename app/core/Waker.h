#pragma once

// 由 cxx 生成的桥接代码引用（见 core/src/bridge.rs），不能包含 Qt 头文件。
namespace kestrel {

class CoreBridge;

// Rust 后台线程通过它唤醒 UI 线程。wake() 是整个程序中唯一允许在非 UI 线程调用的 C++ 代码。
class Waker {
public:
    explicit Waker(CoreBridge* target) : m_target(target) {}
    void wake() const;

private:
    CoreBridge* m_target;
};

} // namespace kestrel
