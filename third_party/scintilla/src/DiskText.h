// Kestrel 大文件存储：磁盘快照不变，编辑只改变片段引用；小文件沿用原 gap buffer。
#ifndef DISKTEXT_H
#define DISKTEXT_H
#include <string>
#include <vector>
#include <memory>

namespace Scintilla::Internal {
class DiskText {
public:
    struct Checkpoint { Sci::Line line; Sci::Position position; };
    // 只保存字节偏移，不持有调用方的缓冲区，也不依赖窗口或映射句柄。
    struct Index {
        std::vector<Checkpoint> lines;
        std::vector<Checkpoint> bytes;
        Sci::Line count = 1;
        Sci::Position length = 0;
        bool afterCr = false;
        void Append(const char *data, Sci::Position size);
        void AddLine(Sci::Position start);
    };
private:
    struct Backing;
    struct Piece { Sci::Position end, source, length; bool added; };
    SplitVector<char> memory;
    std::unique_ptr<Backing> backing;
    std::string added;
    std::vector<Piece> pieces;
    mutable std::string range;
    Sci::Position length = 0;
    Index index;
    // 相邻绘制、命中和行号查询共享原始行首；编辑只改变 Piece 位移，不会使原始偏移失效。
    static constexpr size_t recentLines = 128;
    mutable Checkpoint recent[recentLines]{};
    Checkpoint Scan(Checkpoint mark, Sci::Position position, Sci::Line line) const noexcept;
    size_t Locate(Sci::Position position) const noexcept;
    size_t Cut(Sci::Position position);
    void Reindex();
public:
    DiskText();
    ~DiskText();
    // 只在尚未绑定视口的新文档上安装已完成解码的不可变 UTF-8 快照。
    void Open(const wchar_t *path, Sci::Position skip, Index *prepared);
    bool IsDisk() const noexcept { return bool(backing); }
    Sci::Position Length() const noexcept;
    char ValueAt(Sci::Position position) const noexcept;
    char OriginalAt(Sci::Position position) const noexcept;
    Sci::Position OriginalLineStart(Sci::Line line) const noexcept;
    Sci::Line OriginalLineAt(Sci::Position position) const noexcept;
    Sci::Line OriginalLines() const noexcept { return index.count; }
    // 指针仅在下一次访问映射窗口或编辑之前有效。
    const char *At(Sci::Position position, Sci::Position &available) const noexcept;
    void GetRange(char *out, Sci::Position position, Sci::Position count) const;
    const char *RangePointer(Sci::Position position, Sci::Position count);
    const char *BufferPointer();
    Sci::Position GapPosition() const noexcept;
    const char *ElementPointer(Sci::Position position) const noexcept;
    void ReAllocate(Sci::Position count);
    void InsertFromArray(Sci::Position position, const char *data, Sci::Position start, Sci::Position count);
    void DeleteRange(Sci::Position position, Sci::Position count);
};
}
#endif
