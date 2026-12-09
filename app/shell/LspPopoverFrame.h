#pragma once

#include <QPoint>
#include <QRect>
#include <QSize>
#include <QWidget>

#include "theme/Theme.h"

namespace kestrel {

// 补全浮层与悬停浮层共用的无边框圆角外框组件：
// - 不抢占编辑器焦点（Qt::Tool + WindowDoesNotAcceptFocus + WA_ShowWithoutActivating + NoFocus）
// - 复用 PopoverShadow 9-slice 软阴影与主题描边令牌（#LspPopoverCard）
// - 相对光标/符号定位并在靠近屏幕上下左右边缘时自动翻转与夹紧
class LspPopoverFrame : public QWidget {
    Q_OBJECT

public:
    explicit LspPopoverFrame(const Theme& theme, QWidget* parent = nullptr);

    QWidget* card() const { return m_card; }
    // 返回去除透明阴影外边距后的可见卡片全局矩形，供悬停指针靠近判断使用
    QRect cardRectGlobal() const;

    // 定位算法借鉴 microsoft/vscode suggestWidget.ts（MIT License, Copyright (c) Microsoft Corporation）：
    // 按首选方向（下方或上方）比较屏幕可用高度，空间不足且另一侧更大时翻转，同时横向夹紧到屏幕可用区域内。
    void placeAt(const QPoint& globalAnchorTopLeft, int lineHeight, const QSize& desiredCardSize,
                 bool preferAbove = false);

    virtual void applyTheme(const Theme& theme);

protected:
    void paintEvent(QPaintEvent* event) override;
    void showEvent(QShowEvent* event) override;

    Theme m_theme;
    QWidget* m_card = nullptr;
};

} // namespace kestrel
