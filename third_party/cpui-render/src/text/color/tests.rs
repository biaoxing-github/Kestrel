use super::glyph;

/// Layers are filled in order with their palette colors, onto a clear image as large as all of
/// them.
#[test]
fn layered_glyphs_paint_each_layer_in_its_color() {
    let font = skrifa::Font::new(crate::text::test_font::color_font(), 0).unwrap();
    // 1000 units per em at 10 pixels: B covers 0–6, C 3–9 pixels.
    let image = glyph(&font, 1, 10.0, 0.0, 0.0).expect("A is a color glyph");
    assert_eq!(
        (image.left, image.top, image.width, image.height),
        (0, 9, 9, 9)
    );
    let at = |x: usize, y: usize| {
        let i = (y * usize::from(image.width) + x) * 4;
        [
            image.data[i],
            image.data[i + 1],
            image.data[i + 2],
            image.data[i + 3],
        ]
    };
    // Rows count down from the top, 9 pixels above the baseline.
    assert_eq!(at(1, 7), [255, 0, 0, 255], "red alone");
    assert_eq!(at(7, 1), [0, 0, 255, 128], "blue alone");
    assert_eq!(at(4, 4), [127, 0, 128, 255], "blue over red");
    assert_eq!(at(1, 1), [0; 4], "clear outside the layers");
    // Glyphs without layers have no color form.
    assert!(glyph(&font, 2, 10.0, 0.0, 0.0).is_none());
}
