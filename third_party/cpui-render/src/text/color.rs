//! Color glyphs: layered outlines (`COLR`) and embedded images (`sbix`, `CBDT`), as straight RGBA.

use skrifa::font::glyph::bitmap::{BitmapSource, Pixels};
use skrifa::font::glyph::color::{Brush, ColorVersion, CompositeMode, PaintSink};
use skrifa::raw::types::{BoundingBox, GlyphId, Matrix};
use skrifa::{DrawMemory, Font, PathSink, ScalerFont};
use zeno::{Fill, Style, Vector};

use crate::text::font::postscript_name;
use crate::text::glyphs::{Glyph, GlyphFormat, mask};
use crate::text::system_outline::GlyphPath;

/// Largest emoji image accepted, in pixels: far above any strike.
const STRIKE_PIXELS: usize = 1024 * 1024;

/// The color of layers painted in the text's own color. The image is shared by every text color.
const FOREGROUND: [f32; 4] = [128.0 / 255.0, 128.0 / 255.0, 128.0 / 255.0, 1.0];

/// Draws `glyph` of `font` in color at `size` pixels per em, moved right by `dx` pixels and
/// slanted by `slant` (horizontal shift per unit of height); `None` if it has no color form.
pub(crate) fn glyph(font: &Font, glyph: u16, size: f32, dx: f32, slant: f32) -> Option<Glyph> {
    layered(font, glyph, size, dx, slant).or_else(|| bitmap(font, glyph, size))
}

/// Paints a `COLR` glyph whose layers are filled with solid colors.
///
/// Version 0 has only those. Others, with gradients, clips or blend modes, are drawn from their
/// outline instead.
fn layered(font: &Font, glyph: u16, size: f32, dx: f32, slant: f32) -> Option<Glyph> {
    let glyphs = font.color_glyphs();
    let id = GlyphId::new(u32::from(glyph));
    let color = glyphs.get_with_version(id, ColorVersion::V0).or_else(|| glyphs.get(id))?;
    let scale = size / f32::from(font.units_per_em());
    let mut painter = Painter {
        scaler: ScalerFont::force_unhinted(font.clone(), None),
        palette: font.palettes().get(0).map_or(&[], |palette| palette.colors()),
        transforms: vec![Matrix {
            xx: scale,
            yx: 0.0,
            xy: scale * slant,
            yy: scale,
            dx: 0.0,
            dy: 0.0,
        }],
        clip: None,
        layers: Vec::new(),
        supported: true,
    };
    color.paint(&mut painter).ok()?;
    if !painter.supported || painter.layers.is_empty() {
        return None;
    }
    let offset = Vector::new(dx, 0.0);
    let masks: Vec<_> = painter
        .layers
        .iter()
        .map(|(path, color)| {
            let (coverage, at) = mask(path, Style::Fill(Fill::NonZero), None, offset);
            (coverage, at, color)
        })
        .collect();
    let left = masks.iter().map(|(_, at, _)| at.left).min()?;
    let top = masks.iter().map(|(_, at, _)| at.top).max()?;
    let right = masks.iter().map(|(_, at, _)| at.left + at.width as i32).max()?;
    let bottom = masks.iter().map(|(_, at, _)| at.top - at.height as i32).min()?;
    let (width, height) = ((right - left) as usize, (top - bottom) as usize);
    // Premultiplied while compositing.
    let mut pixels = vec![[0.0_f32; 4]; width * height];
    for (coverage, at, color) in &masks {
        let (x0, y0) = ((at.left - left) as usize, (top - at.top) as usize);
        for (row, line) in coverage.chunks_exact((at.width as usize).max(1)).enumerate() {
            let target = &mut pixels[(y0 + row) * width + x0..][..line.len()];
            for (pixel, &cover) in target.iter_mut().zip(line) {
                let alpha = color[3] * f32::from(cover) / 255.0;
                for channel in 0..3 {
                    pixel[channel] = color[channel] * alpha + pixel[channel] * (1.0 - alpha);
                }
                pixel[3] = alpha + pixel[3] * (1.0 - alpha);
            }
        }
    }
    let data: Vec<u8> = pixels.iter().flat_map(|&[r, g, b, a]| straight([r, g, b], a)).collect();
    Some(Glyph {
        width: width as u16,
        height: height as u16,
        left: left as i16,
        top: top as i16,
        format: GlyphFormat::Color,
        data: data.into(),
    })
}

/// Straight 8-bit RGBA of a premultiplied color with alpha `a`, both from 0 to 1.
fn straight(rgb: [f32; 3], a: f32) -> [u8; 4] {
    if a <= 0.0 {
        return [0; 4];
    }
    let byte = |value: f32| (value * 255.0).round().clamp(0.0, 255.0) as u8;
    [
        byte(rgb[0] / a),
        byte(rgb[1] / a),
        byte(rgb[2] / a),
        byte(a),
    ]
}

/// Collects the solid layers of a color glyph as paths in pixels.
struct Painter<'a> {
    /// Draws clip outlines in font units.
    scaler: ScalerFont,
    palette: &'a [skrifa::font::glyph::color::Color],
    /// The current transformation last, from font units to pixels.
    transforms: Vec<Matrix<f32>>,
    /// The glyph outline clipped to. Clips within clips would need their intersection.
    clip: Option<GlyphPath>,
    /// Each filled outline with its straight color.
    layers: Vec<(GlyphPath, [f32; 4])>,
    /// Whether every operation so far could be painted.
    supported: bool,
}

impl Painter<'_> {
    /// The outline of `glyph` under the current transformation.
    fn outline(&self, glyph: GlyphId) -> Option<GlyphPath> {
        let mut path = GlyphPath::default();
        let transform = *self.transforms.last()?;
        let mut sink = Transformed {
            path: &mut path,
            transform,
        };
        self.scaler.outline(glyph)?.draw(DrawMemory::Scratch, &mut sink).ok()?;
        Some(path)
    }

    fn color(&self, palette_index: u16, alpha: f32) -> [f32; 4] {
        let mut color = match self.palette.get(usize::from(palette_index)) {
            Some(c) => [c.red, c.green, c.blue, c.alpha].map(|v| f32::from(v) / 255.0),
            None => FOREGROUND,
        };
        color[3] *= alpha.clamp(0.0, 1.0);
        color
    }
}

impl PaintSink for Painter<'_> {
    fn push_transform(&mut self, t: Matrix<f32>) {
        let Some(&a) = self.transforms.last() else {
            return;
        };
        self.transforms.push(Matrix {
            xx: a.xx * t.xx + a.xy * t.yx,
            yx: a.yx * t.xx + a.yy * t.yx,
            xy: a.xx * t.xy + a.xy * t.yy,
            yy: a.yx * t.xy + a.yy * t.yy,
            dx: a.xx * t.dx + a.xy * t.dy + a.dx,
            dy: a.yx * t.dx + a.yy * t.dy + a.dy,
        });
    }

    fn pop_transform(&mut self) {
        if self.transforms.len() > 1 {
            self.transforms.pop();
        }
    }

    fn push_clip_glyph(&mut self, glyph: GlyphId) {
        match self.outline(glyph).filter(|_| self.clip.is_none()) {
            Some(path) => self.clip = Some(path),
            None => self.supported = false,
        }
    }

    fn push_clip_box(&mut self, _clip_box: BoundingBox<f32>) {
        self.supported = false;
    }

    fn pop_clip(&mut self) {
        self.clip = None;
    }

    fn fill(&mut self, brush: Brush<'_>) {
        match (brush, &self.clip) {
            (
                Brush::Solid {
                    palette_index,
                    alpha,
                },
                Some(clip),
            ) => {
                let color = self.color(palette_index, alpha);
                self.layers.push((clip.clone(), color));
            }
            _ => self.supported = false,
        }
    }

    fn fill_glyph(&mut self, glyph: GlyphId, transform: Option<Matrix<f32>>, brush: Brush<'_>) {
        // Each layer of version 0 comes here: an outline filled with one color.
        match (brush, transform, self.clip.is_none(), self.outline(glyph)) {
            (
                Brush::Solid {
                    palette_index,
                    alpha,
                },
                None,
                true,
                Some(path),
            ) => {
                let color = self.color(palette_index, alpha);
                self.layers.push((path, color));
            }
            _ => self.supported = false,
        }
    }

    fn push_layer(&mut self, mode: CompositeMode) {
        // Layers drawn over others composite as if painted directly.
        if mode != CompositeMode::SrcOver {
            self.supported = false;
        }
    }
}

/// Appends an outline to a path through a transformation.
struct Transformed<'a> {
    path: &'a mut GlyphPath,
    transform: Matrix<f32>,
}

impl Transformed<'_> {
    fn point(&self, x: f32, y: f32) -> (f32, f32) {
        let t = self.transform;
        (t.xx * x + t.xy * y + t.dx, t.yx * x + t.yy * y + t.dy)
    }
}

impl PathSink for Transformed<'_> {
    fn move_to(&mut self, x: f32, y: f32) {
        let (x, y) = self.point(x, y);
        self.path.move_to(x, y);
    }

    fn line_to(&mut self, x: f32, y: f32) {
        let (x, y) = self.point(x, y);
        self.path.line_to(x, y);
    }

    fn quad_to(&mut self, cx: f32, cy: f32, x: f32, y: f32) {
        let ((cx, cy), (x, y)) = (self.point(cx, cy), self.point(x, y));
        self.path.quad_to(cx, cy, x, y);
    }

    fn curve_to(&mut self, cx0: f32, cy0: f32, cx1: f32, cy1: f32, x: f32, y: f32) {
        let ((cx0, cy0), (cx1, cy1)) = (self.point(cx0, cy0), self.point(cx1, cy1));
        let (x, y) = self.point(x, y);
        self.path.curve_to(cx0, cy0, cx1, cy1, x, y);
    }

    fn close(&mut self) {
        self.path.close();
    }
}

/// Draws the embedded color image of `glyph`, from the smallest strike at least `size` pixels
/// per em, scaled to that size.
fn bitmap(font: &Font, glyph: u16, size: f32) -> Option<Glyph> {
    let strikes = font.bitmap_strikes();
    if !matches!(
        strikes.source(),
        Some(BitmapSource::Sbix | BitmapSource::Cbdt)
    ) {
        return None;
    }
    let bitmap = strikes.select_bitmap(GlyphId::new(u32::from(glyph)), Some(size))?;
    let (width, height, rgba) = match bitmap.pixels() {
        Pixels::Png(png) => crate::png::decode(png, STRIKE_PIXELS).ok()?,
        Pixels::Bgra(bgra) => {
            let pixels = bgra.data().as_chunks::<4>().0.iter().flat_map(|&[b, g, r, a]| {
                let a = f32::from(a) / 255.0;
                straight([r, g, b].map(|c| f32::from(c) / 255.0), a)
            });
            (bgra.width(), bgra.height(), pixels.collect())
        }
        Pixels::Mask(_) => return None,
    };
    if width == 0 || height == 0 {
        return None;
    }
    // Bearings in font units scale with the size; the image with the strike.
    let units = size / f32::from(font.units_per_em());
    let extents = bitmap.extents();
    let left = ((bitmap.x_bearing() as f32 + extents.x_bearing) * units).round();
    let mut top = (bitmap.y_bearing() as f32 + extents.y_bearing) * units;
    // The system draws Apple's emoji, which state no offset, 100 of their 800 units lower.
    if bitmap.inner_y_bearing() == 0 && postscript_name(font).as_deref() == Some("AppleColorEmoji")
    {
        top -= 100.0 * units;
    }
    let top = top.round();
    let scale = size / f32::from(bitmap.ppem().max(1));
    let target = |pixels: u32| ((pixels as f32 * scale).round() as u32).max(1);
    let (w, h) = (target(width), target(height));
    let data = crate::scale_rgba(&rgba, width, (0, 0, width, height), (w, h));
    Some(Glyph {
        width: w as u16,
        height: h as u16,
        left: left as i16,
        top: top as i16,
        format: GlyphFormat::Color,
        data: data.into(),
    })
}

#[cfg(test)]
mod tests;
