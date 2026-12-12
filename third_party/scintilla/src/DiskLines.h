// 稀疏原始行索引与行片段：编辑只分割相邻片段，后续行首以位移表示。
#ifndef DISKLINES_H
#define DISKLINES_H
namespace Scintilla::Internal {
template <typename POS>
class DiskLines {
    Partitioning<POS> dense;
    const DiskText *text = nullptr;
    struct Piece { Sci::Line first, count; Sci::Position delta; bool original; };
    std::vector<Piece> pieces;
    Sci::Line count = 2;
    size_t Cut(Sci::Line line) {
        Sci::Line at = 0;
        for (size_t i = 0; i < pieces.size(); ++i) {
            auto p = pieces[i];
            if (at == line) return i;
            if (line < at + p.count) {
                pieces[i].count = line - at;
                p.first += line - at;
                p.count -= line - at;
                pieces.insert(pieces.begin() + i + 1, p);
                return i + 1;
            }
            at += p.count;
        }
        return pieces.size();
    }
public:
    explicit DiskLines(size_t size) : dense(size) {}
    void Open(const DiskText *source) {
        text = source;
        count = text->OriginalLines() + 1;
        pieces = {{0, count, 0, true}};
    }
    Sci::Line Partitions() const noexcept { return text ? count - 1 : dense.Partitions(); }
    void ReAllocate(ptrdiff_t n) { if (!text) dense.ReAllocate(n); }
    Sci::Position PositionFromPartition(Sci::Line line) const noexcept {
        if (!text) return dense.PositionFromPartition(static_cast<POS>(line));
        if (line < 0 || line >= count) return 0;
        for (const auto &p : pieces) {
            if (line < p.count) return (p.original ? text->OriginalLineStart(p.first + line) : 0) + p.delta;
            line -= p.count;
        }
        return 0;
    }
    Sci::Line PartitionFromPosition(Sci::Position pos) const noexcept {
        if (!text) return dense.PartitionFromPosition(static_cast<POS>(pos));
        // 未编辑的文档先在检查点上定位，避免每次二分都访问不同映射窗口。
        if (pieces.size() == 1 && pieces.front().original)
            return text->OriginalLineAt(pos);
        Sci::Line lo = 0, hi = count - 2;
        while (lo < hi) {
            const auto mid = (lo + hi + 1) / 2;
            if (PositionFromPartition(mid) <= pos) lo = mid; else hi = mid - 1;
        }
        return lo;
    }
    void InsertText(Sci::Line line, Sci::Position delta) noexcept {
        if (!text) { dense.InsertText(static_cast<POS>(line), static_cast<POS>(delta)); return; }
        const auto first = Cut(line + 1);
        for (size_t i = first; i < pieces.size(); ++i) pieces[i].delta += delta;
    }
    void InsertPartition(Sci::Line line, Sci::Position position) {
        if (!text) { dense.InsertPartition(static_cast<POS>(line), static_cast<POS>(position)); return; }
        const auto at = Cut(line);
        pieces.insert(pieces.begin() + at, {0, 1, position, false});
        ++count;
    }
    template<typename T> void InsertPartitions(Sci::Line line, const T *positions, size_t n) {
        if (!text) {
            if constexpr (std::is_same_v<T, POS>) dense.InsertPartitions(static_cast<POS>(line), positions, n);
            else dense.InsertPartitionsWithCast(static_cast<POS>(line), positions, n);
            return;
        }
        const auto at = Cut(line);
        std::vector<Piece> inserted;
        inserted.reserve(n);
        for (size_t i = 0; i < n; ++i) inserted.push_back({0, 1, positions[i], false});
        pieces.insert(pieces.begin() + at, inserted.begin(), inserted.end());
        count += n;
    }
    void InsertPartitionsWithCast(Sci::Line line, const Sci::Position *positions, size_t n) {
        InsertPartitions(line, positions, n);
    }
    void SetPartitionStartPosition(Sci::Line line, Sci::Position position) noexcept {
        if (!text) { dense.SetPartitionStartPosition(static_cast<POS>(line), static_cast<POS>(position)); return; }
        if (line < 0 || line >= count) return;
        const auto at = Cut(line);
        Cut(line + 1);
        pieces[at] = {0, 1, position, false};
    }
    void RemovePartition(Sci::Line line) {
        if (!text) { dense.RemovePartition(static_cast<POS>(line)); return; }
        const auto at = Cut(line);
        Cut(line + 1);
        pieces.erase(pieces.begin() + at);
        --count;
    }
    void DeleteAll() {
        if (!text) { dense.DeleteAll(); return; }
        pieces = {{0, 1, 0, false}, {0, 1, 0, false}};
        count = 2;
    }
};
}
#endif
