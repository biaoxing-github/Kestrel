#include <cstddef>
#include <cstdint>
#include <cassert>
#include <algorithm>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>
#include <memory>
#define NOMINMAX
#include <windows.h>
#include "Position.h"
#include "Debugging.h"
#include "SplitVector.h"
#include "DiskText.h"

using namespace Scintilla::Internal;

struct DiskText::Backing {
    HANDLE file = INVALID_HANDLE_VALUE;
    HANDLE mapping = nullptr;
    mutable const char *view = nullptr;
    mutable Sci::Position start = -1, mapped = 0;
    Sci::Position size = 0, skip = 0;
    static constexpr Sci::Position window = 1 << 20;
    ~Backing() {
        if (view) UnmapViewOfFile(view);
        if (mapping) CloseHandle(mapping);
        if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
    }
    // 映射窗口固定为 1 MiB；扫描和搜索经过的页不会一直留在进程工作集中。
    const char *At(Sci::Position position, Sci::Position &available) const {
        position += skip;
        if (position < start || position >= start + mapped) {
            if (view) { UnmapViewOfFile(view); view = nullptr; }
            start = position / window * window;
            mapped = std::min(window, size - start);
            const auto offset = static_cast<uint64_t>(start);
            view = static_cast<const char *>(MapViewOfFile(mapping, FILE_MAP_READ,
                static_cast<DWORD>(offset >> 32), static_cast<DWORD>(offset), static_cast<SIZE_T>(mapped)));
            // 快照打开后的映射失败不可恢复：通过 noexcept 调用时直接 terminate。
            if (!view) throw std::runtime_error("映射大文件快照失败");
        }
        available = start + mapped - position;
        return view + position - start;
    }
};

DiskText::DiskText() = default;
DiskText::~DiskText() = default;
void DiskText::Open(const wchar_t *path, Sci::Position skip) {
    auto next = std::make_unique<Backing>();
    next->file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (next->file == INVALID_HANDLE_VALUE) throw std::runtime_error("打开大文件快照失败");
    LARGE_INTEGER size;
    if (!GetFileSizeEx(next->file, &size)) throw std::runtime_error("读取大文件快照大小失败");
    next->size = size.QuadPart;
    next->skip = skip;
    if (next->size < skip) throw std::runtime_error("大文件快照缺少 BOM 字节");
    if (next->size) {
        next->mapping = CreateFileMappingW(next->file, nullptr, PAGE_READONLY, 0, 0, nullptr);
        if (!next->mapping) throw std::runtime_error("创建大文件快照映射失败");
    }
    length = next->size - skip;
    backing = std::move(next);
    if (length) pieces.push_back({length, 0, length, false});
    originalLength = length;
    checkpoints.push_back({0, 0});
    byteCheckpoints.push_back({0, 0});
    Sci::Position nextByteCheckpoint = 1 << 16;
    // 行索引按 64 行稀疏；字节检查点同时限制超长单行的定位扫描距离。
    Sci::Position at = 0;
    bool afterCr = false;
    while (at < length) {
        Sci::Position available;
        const char *data = backing->At(at, available);
        for (Sci::Position i = 0; i < available; ++i, ++at) {
            const char ch = data[i];
            // 延后 CR 的行首提交，跨窗口 CRLF 也只产生一个换行。
            if (afterCr && ch != '\n') {
                if (originalLines % 64 == 0) checkpoints.push_back({originalLines, at});
                ++originalLines;
            }
            if (ch == '\n') {
                if (originalLines % 64 == 0) checkpoints.push_back({originalLines, at + 1});
                ++originalLines;
            }
            afterCr = ch == '\r';
            // 检查点表示下一位置；不落在尚待判定的 CR 或 CRLF 中间。
            if (at + 1 >= nextByteCheckpoint && !afterCr) {
                byteCheckpoints.push_back({originalLines - 1, at + 1});
                nextByteCheckpoint = at + 1 + (1 << 16);
            }
        }
    }
    if (afterCr) {
        if (originalLines % 64 == 0) checkpoints.push_back({originalLines, length});
        ++originalLines;
    }
}
// 联合两组检查点后，只逐块扫描两者中更靠近目标的剩余区间。
DiskText::Checkpoint DiskText::Scan(Checkpoint mark, Sci::Position position, Sci::Line line) const noexcept {
    while (mark.position < position && mark.line < line) {
        Sci::Position available;
        const auto *data = backing->At(mark.position, available);
        const auto n = std::min(available, position - mark.position);
        Sci::Position i = 0;
        while (i < n && mark.line < line) {
            const char ch = data[i++];
            if (ch == '\r') {
                // 下一字节可能位于另一映射窗口；仅在当前指针不再被使用时访问它。
                const auto next = i < available ? data[i] : OriginalAt(mark.position + i);
                if (next == '\n') {
                    if (i == position - mark.position) return {mark.line, position};
                    ++i;
                }
                ++mark.line;
            } else if (ch == '\n') {
                ++mark.line;
            }
        }
        mark.position += i;
    }
    return mark;
}

Sci::Position DiskText::OriginalLineStart(Sci::Line line) const noexcept {
    if (line == originalLines) return originalLength;
    if (line < 0 || line > originalLines) return 0;
    auto mark = checkpoints[static_cast<size_t>(line / 64)];
    // 字节检查点可能已经进入这一行的正文，因此只接受更早的行。
    const auto candidate = std::lower_bound(byteCheckpoints.begin(), byteCheckpoints.end(), line,
        [](const Checkpoint &item, Sci::Line target) { return item.line < target; });
    if (candidate != byteCheckpoints.begin() && (candidate - 1)->position > mark.position)
        mark = *(candidate - 1);
    return Scan(mark, originalLength, line).position;
}

Sci::Line DiskText::OriginalLineAt(Sci::Position position) const noexcept {
    if (position <= 0) return 0;
    if (position >= originalLength) return originalLines - 1;
    const auto byPosition = [position](const auto &marks) {
        return *(std::upper_bound(marks.begin(), marks.end(), position,
            [](Sci::Position target, const Checkpoint &item) { return target < item.position; }) - 1);
    };
    const auto byLine = byPosition(checkpoints);
    const auto byByte = byPosition(byteCheckpoints);
    return Scan(byLine.position > byByte.position ? byLine : byByte, position, originalLines).line;
}
Sci::Position DiskText::Length() const noexcept { return backing ? length : memory.Length(); }
size_t DiskText::Locate(Sci::Position position) const noexcept {
    return std::upper_bound(pieces.begin(), pieces.end(), position,
        [](Sci::Position p, const Piece &piece) { return p < piece.end; }) - pieces.begin();
}
char DiskText::OriginalAt(Sci::Position position) const noexcept {
    if (position < 0 || position >= backing->size - backing->skip) return 0;
    Sci::Position available;
    return *backing->At(position, available);
}
char DiskText::ValueAt(Sci::Position position) const noexcept {
    if (!backing) return memory.ValueAt(position);
    if (position < 0 || position >= length) return 0;
    const auto &p = pieces[Locate(position)];
    const auto source = p.source + position - (p.end - p.length);
    return p.added ? added[source] : OriginalAt(source);
}
const char *DiskText::At(Sci::Position position, Sci::Position &available) const noexcept {
    const auto &piece = pieces[Locate(position)];
    const auto source = piece.source + position - (piece.end - piece.length);
    available = piece.end - position;
    if (piece.added) return added.data() + source;
    Sci::Position mapped;
    const auto *data = backing->At(source, mapped);
    available = std::min(available, mapped);
    return data;
}
void DiskText::GetRange(char *out, Sci::Position position, Sci::Position count) const {
    if (!backing) { memory.GetRange(out, position, count); return; }
    auto index = Locate(position);
    while (count > 0) {
        const auto &p = pieces[index++];
        const auto source = p.source + position - (p.end - p.length);
        auto remaining = std::min(count, p.end - position);
        position += remaining;
        count -= remaining;
        if (p.added) { std::memcpy(out, added.data() + source, remaining); out += remaining; }
        else {
            auto at = source;
            while (remaining) {
                Sci::Position available;
                const char *data = backing->At(at, available);
                const auto n = std::min(available, remaining);
                std::memcpy(out, data, n);
                out += n; at += n; remaining -= n;
            }
        }
    }
}
const char *DiskText::RangePointer(Sci::Position position, Sci::Position count) {
    if (!backing) return memory.RangePointer(position, count);
    // RangePointer 经 CellBuffer 的 noexcept 路径调用；分配或映射失败时终止。
    range.resize(count);
    GetRange(range.data(), position, count);
    return range.c_str();
}
const char *DiskText::BufferPointer() { return backing ? RangePointer(0, length) : memory.BufferPointer(); }
Sci::Position DiskText::GapPosition() const noexcept { return backing ? length : memory.GapPosition(); }
const char *DiskText::ElementPointer(Sci::Position position) const noexcept { return memory.ElementPointer(position); }
void DiskText::ReAllocate(Sci::Position count) { if (!backing) memory.ReAllocate(count); }
void DiskText::Reindex() {
    Sci::Position end = 0;
    for (auto &p : pieces) { end += p.length; p.end = end; }
    length = end;
    // 显式请求全文指针所产生的副本在下一次编辑时立即释放。
    std::string().swap(range);
}
size_t DiskText::Cut(Sci::Position position) {
    if (position == length) return pieces.size();
    const auto i = Locate(position);
    auto p = pieces[i];
    const auto left = position - (p.end - p.length);
    if (!left) return i;
    pieces[i].length = left;
    pieces[i].end = position;
    p.source += left;
    p.length -= left;
    pieces.insert(pieces.begin() + i + 1, p);
    return i + 1;
}
void DiskText::InsertFromArray(Sci::Position position, const char *data, Sci::Position start, Sci::Position count) {
    if (!backing) { memory.InsertFromArray(position, data, start, count); return; }
    const auto i = Cut(position);
    const auto source = static_cast<Sci::Position>(added.size());
    added.append(data + start, count);
    if (i && pieces[i - 1].added && pieces[i - 1].source + pieces[i - 1].length == source)
        pieces[i - 1].length += count;
    else pieces.insert(pieces.begin() + i, {0, source, count, true});
    Reindex();
}
void DiskText::DeleteRange(Sci::Position position, Sci::Position count) {
    if (!backing) { memory.DeleteRange(position, count); return; }
    const auto first = Cut(position);
    const auto last = Cut(position + count);
    pieces.erase(pieces.begin() + first, pieces.begin() + last);
    Reindex();
}
