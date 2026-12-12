// Kestrel 大文件存储：磁盘快照不变，编辑只改变片段引用；小文件沿用原 gap buffer。
#ifndef DISKTEXT_H
#define DISKTEXT_H
#include <string>
#include <vector>
#include <memory>

namespace Scintilla::Internal {
class DiskText {
    struct Backing;
    struct Piece { Sci::Position end, source, length; bool added; };
    SplitVector<char> memory;
    std::unique_ptr<Backing> backing;
    std::string added;
    std::vector<Piece> pieces;
    mutable std::string range;
    Sci::Position length = 0;
    struct Checkpoint { Sci::Line line; Sci::Position position; };
    std::vector<Checkpoint> checkpoints;
    std::vector<Checkpoint> byteCheckpoints;
    Checkpoint Scan(Checkpoint mark, Sci::Position position, Sci::Line line) const noexcept;
    Sci::Line originalLines = 1;
    Sci::Position originalLength = 0;
    size_t Locate(Sci::Position position) const noexcept;
    size_t Cut(Sci::Position position);
    void Reindex();
public:
    DiskText();
    ~DiskText();
    // 只在尚未绑定视口的新文档上安装已完成解码的不可变 UTF-8 快照。
    void Open(const wchar_t *path, Sci::Position skip);
    bool IsDisk() const noexcept { return bool(backing); }
    Sci::Position Length() const noexcept;
    char ValueAt(Sci::Position position) const noexcept;
    char OriginalAt(Sci::Position position) const noexcept;
    Sci::Position OriginalLineStart(Sci::Line line) const noexcept;
    Sci::Line OriginalLineAt(Sci::Position position) const noexcept;
    Sci::Line OriginalLines() const noexcept { return originalLines; }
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
