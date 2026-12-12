//! 与 Qt 样式表一致的滚动条；编辑器与文件树各自仍持有自己的滚动位置。
use crate::preferences::Palette;
use cpui::{Rect, Sizing, Style, Ui};

/// 对应 Qt 样式表的滚动条宽度，单位为界面逻辑像素。
pub(crate) const WIDTH: f32 = 6.0;

/// 位置、可见量和最大位移使用同一个单位（显示行或像素）。
#[derive(Clone, Copy)]
pub(crate) struct Range {
    pub offset: f32,
    pub page: f32,
    pub max: f32,
}

/// 手势只记录按下时在滑块内的位置；滚动范围每帧由实际内容更新。
#[derive(Default)]
pub(crate) struct Scrollbar(Option<f32>);

impl Scrollbar {
    /// 在父容器的右侧或底侧描绘滑块，返回点按轨道或拖拽产生的新位置。
    pub fn draw(
        &mut self,
        ui: &mut Ui<'_>,
        pal: &Palette,
        horizontal: bool,
        track: f32,
        range: Option<Range>,
    ) -> Option<f32> {
        let Some(Range { offset, page, max }) = range else {
            self.0 = None;
            return None;
        };
        let length = (track * page / (page + max)).max(24.0).min(track);
        let travel = track - length;
        if travel <= 0.0 {
            self.0 = None;
            return None;
        }
        let start = travel * (offset / max).clamp(0.0, 1.0);
        let mut target = None;
        let edge = if horizontal {
            Style::stack()
                .absolute()
                .left(0)
                .bottom(0)
                .size(track, WIDTH)
        } else {
            Style::stack().absolute().top(0).right(0).size(WIDTH, track)
        };
        ui.container(edge).children(|ui| {
            let rail = ui.canvas(Sizing::FILL, Sizing::FILL).paint(|_| {});
            let rect = rail.rect();
            // 单独命中滑块，否则鼠标从轨道移到滑块时 CPUI 不会重绘悬停色。
            let handle = if horizontal {
                Style::stack().absolute().left(start).size(length, WIDTH)
            } else {
                Style::stack().absolute().top(start).size(WIDTH, length)
            };
            let thumb = ui.container(handle).children(|ui| {
                ui.canvas(Sizing::FILL, Sizing::FILL).paint(|p| {
                    let (w, h) = p.size();
                    let token = if p.response().hovered() || p.response().pressed() {
                        "scrollbar-thumb-hover"
                    } else {
                        "scrollbar-thumb"
                    };
                    p.rounded(Rect::new(0.0, 0.0, w, h), 2.0, pal.c(token));
                })
            });
            ui.grab(&thumb);
            let at = ui
                .pointer()
                .map(|(x, y)| if horizontal { x - rect.x } else { y - rect.y });
            if let Some(at) = at {
                if thumb.pressed() || thumb.released() {
                    let grab = self.0.get_or_insert(at - start);
                    target = Some(((at - *grab) / travel).clamp(0.0, 1.0) * max);
                } else if rail.clicked() {
                    let next = if at < start {
                        offset - page
                    } else {
                        offset + page
                    };
                    target = Some(next.clamp(0.0, max));
                }
            }
            if !thumb.pressed() {
                self.0 = None;
            }
        });
        target
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use cpui::{App, Context, Offscreen};

    struct Scene {
        pal: Palette,
        scrollbar: Scrollbar,
        range: Option<Range>,
        horizontal: bool,
    }

    impl App for Scene {
        fn ui(&mut self, ui: &mut Ui<'_>) {
            ui.container(Style::stack().fill()).children(|ui| {
                if let Some(offset) =
                    self.scrollbar
                        .draw(ui, &self.pal, self.horizontal, 160.0, self.range)
                {
                    self.range.as_mut().unwrap().offset = offset;
                    ui.request_repaint();
                }
            });
        }
    }

    #[test]
    fn qt_thumb_repaints_on_hover_and_drags_on_both_axes() {
        // Everforest 悬停色为画布色 #2d353b 混入 32% 正文色 #dbd1b9；边框抗锯齿像素不参与采样。
        let pal = Palette::compile(
            "shadcn-zinc".into(),
            include_str!("../../../app/resources/themes/shadcn-zinc.json"),
        )
        .unwrap();
        for horizontal in [false, true] {
            let mut app = Scene {
                pal: pal.clone(),
                scrollbar: Scrollbar::default(),
                range: Some(Range {
                    offset: 0.0,
                    page: 20.0,
                    max: 60.0,
                }),
                horizontal,
            };
            let mut ctx = Context::new(pal.native_theme());
            let mut target = Offscreen::new(160.0, 160.0, 1.65).unwrap();
            let at = |along| {
                if horizontal {
                    (along, 157.0)
                } else {
                    (157.0, along)
                }
            };
            let color = |target: &Offscreen, along| {
                let (x, y) = at(along);
                let snapshot = target.snapshot();
                snapshot.pixels
                    [(y * 1.65_f32) as usize * snapshot.width as usize + (x * 1.65_f32) as usize]
                    & 0x00ff_ffff
            };
            ctx.frame(&mut target, &mut app);
            ctx.input.pointer = Some(at(100.0));
            ctx.frame(&mut target, &mut app);
            assert_ne!(color(&target, 10.0), 0x656763);

            // 从轨道移入滑块，不点击；原生定时器只在命中变化时调度绘制。
            ctx.input.pointer = Some(at(10.0));
            assert!(ctx.hover_changed(), "轨道移入滑块必须触发重绘");
            ctx.frame(&mut target, &mut app);
            assert_eq!(color(&target, 10.0), 0x656763);
            ctx.input.pressed = true;
            ctx.input.down = true;
            ctx.frame(&mut target, &mut app);
            ctx.input.pointer = Some(at(70.0));
            ctx.frame(&mut target, &mut app);
            assert_eq!(app.range.unwrap().offset, 30.0, "滑块抓取偏移为 10px");
            ctx.input.released = true;
            ctx.input.down = false;
            ctx.frame(&mut target, &mut app);
            ctx.input.pointer = Some(at(150.0));
            ctx.input.pressed = true;
            ctx.input.down = true;
            ctx.frame(&mut target, &mut app);
            ctx.input.released = true;
            ctx.input.down = false;
            ctx.frame(&mut target, &mut app);
            assert_eq!(app.range.unwrap().offset, 50.0, "点击下方轨道只翻一页");
        }
    }
}
