#include <cstddef>
#include <cstdint>
#include <cassert>
#include <algorithm>
#include <bit>
#if defined(_M_X64) || defined(__SSE2__)
#include <emmintrin.h>
#endif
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
void DiskText::Open(const wchar_t *path, Sci::Position skip, Index *prepared) {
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
    if (prepared) {
        if (prepared->length != length) throw std::runtime_error("索引与快照长度不一致");
        index = std::move(*prepared);
    } else {
        // Qt 只提供快照路径，仍由同一个扫描器从映射窗口建索引。
        while (index.length < length) {
            Sci::Position available;
            const char *data = backing->At(index.length, available);
            index.Append(data, available);
        }
    }
    if (index.afterCr) index.AddLine(length);
}

void DiskText::Index::AddLine(Sci::Position start) {
    if (count % 64 == 0) lines.push_back({count, start});
    ++count;
}

void DiskText::Index::Append(const char *data, Sci::Position size) {
    if (lines.empty()) {
        lines.push_back({0, 0});
        bytes.push_back({0, 0});
    }
    while (size > 0) {
        // 只在块尾保留待定的 CR；下一块以 LF 开头时由 LF 提交行首。
        if (afterCr && data[0] != '\n') AddLine(length);
        const Sci::Position blockSize = std::min<Sci::Position>(size, 1 << 16);
        afterCr = data[blockSize - 1] == '\r';
        const Sci::Position end = blockSize - afterCr;
        Sci::Position i = 0;
#if defined(_M_X64) || defined(__SSE2__)
        // 一次找出 16 字节中的换行符。只遍历命中位，块末留一字节判定跨向量 CRLF。
        for (; i + 16 < blockSize; i += 16) {
            const auto block = _mm_loadu_si128(reinterpret_cast<const __m128i *>(data + i));
            const auto lf = _mm_cmpeq_epi8(block, _mm_set1_epi8('\n'));
            const auto cr = _mm_cmpeq_epi8(block, _mm_set1_epi8('\r'));
            unsigned int breaks = _mm_movemask_epi8(_mm_or_si128(lf, cr));
            while (breaks) {
                const auto offset = i + std::countr_zero(breaks);
                if (data[offset] == '\n' || data[offset + 1] != '\n') AddLine(length + offset + 1);
                breaks &= breaks - 1;
            }
        }
#endif
        for (; i < end; ++i) {
            if (data[i] == '\n' || (data[i] == '\r' && data[i + 1] != '\n')) AddLine(length + i + 1);
        }
        // 块尾 CR 尚未计入行数，字节检查点也必须落在它之前。
        bytes.push_back({count - 1, length + end});
        length += blockSize;
        data += blockSize;
        size -= blockSize;
    }
}

// Rust 写快照时同步借用当前块。异常不得穿越 C ABI，失败时仍由调用方释放索引。
extern "C" bool KestrelIndexAppend(DiskText::Index **index, const char *data, size_t size) noexcept {
    try {
        if (!*index) *index = new DiskText::Index();
        (*index)->Append(data, static_cast<Sci::Position>(size));
        return true;
    } catch (const std::exception &) {
        return false;
    }
}
extern "C" void KestrelIndexFree(DiskText::Index *index) noexcept {
    delete index;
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
    if (line == index.count) return index.length;
    if (line <= 0 || line > index.count || !index.length) return 0;
    auto &cached = recent[static_cast<size_t>(line) % recentLines];
    if (cached.line == line) return cached.position;
    auto mark = index.lines[static_cast<size_t>(line / 64)];
    const auto previous = recent[static_cast<size_t>(line - 1) % recentLines];
    if (previous.line == line - 1 && previous.position > mark.position) mark = previous;
    // 字节检查点可能已经进入这一行的正文，因此只接受更早的行。
    const auto candidate = std::lower_bound(index.bytes.begin(), index.bytes.end(), line,
        [](const Checkpoint &item, Sci::Line target) { return item.line < target; });
    if (candidate != index.bytes.begin() && (candidate - 1)->position > mark.position)
        mark = *(candidate - 1);
    cached = Scan(mark, index.length, line);
    return cached.position;
}

Sci::Line DiskText::OriginalLineAt(Sci::Position position) const noexcept {
    if (position <= 0) return 0;
    if (position >= index.length) return index.count - 1;
    const auto byPosition = [position](const auto &marks) {
        return *(std::upper_bound(marks.begin(), marks.end(), position,
            [](Sci::Position target, const Checkpoint &item) { return target < item.position; }) - 1);
    };
    const auto byLine = byPosition(index.lines);
    const auto byByte = byPosition(index.bytes);
    return Scan(byLine.position > byByte.position ? byLine : byByte, position, index.count).line;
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
