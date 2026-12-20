//! Fateloom's look: night indigo with gold thread and parchment text, and one thread colour per mod. Fonts: Cinzel for headings,
//! Alegreya Sans for text (both SIL Open Font License 1.1, licences in assets/).

use eframe::egui::{self, Color32, FontData, FontDefinitions, FontFamily, FontId, Stroke, TextStyle};
use std::sync::Arc;

pub const NIGHT: Color32 = Color32::from_rgb(0x15, 0x1b, 0x2f);
pub const DEEP: Color32 = Color32::from_rgb(0x0e, 0x13, 0x22);
pub const PANEL: Color32 = Color32::from_rgb(0x1f, 0x27, 0x41);
pub const PANEL_HI: Color32 = Color32::from_rgb(0x2a, 0x34, 0x55);
pub const GOLD: Color32 = Color32::from_rgb(0xd8, 0xb3, 0x6a);
pub const PARCH: Color32 = Color32::from_rgb(0xed, 0xe3, 0xcc);
pub const MUTED: Color32 = Color32::from_rgb(0x9a, 0xa3, 0xbd);
pub const CRIMSON: Color32 = Color32::from_rgb(0xb8, 0x43, 0x4a);
pub const TEAL: Color32 = Color32::from_rgb(0x4f, 0xa3, 0xa5);
pub const VIOLET: Color32 = Color32::from_rgb(0x8a, 0x6b, 0xbe);
pub const SAGE: Color32 = Color32::from_rgb(0x7f, 0xb0, 0x7a);

// The four obelisk colours, the same four threads as in the logo.
pub const OB_BLUE: Color32 = Color32::from_rgb(0x4f, 0x86, 0xe0);
pub const OB_SILVER: Color32 = Color32::from_rgb(0xc4, 0xbc, 0xeb);
pub const OB_GOLD: Color32 = Color32::from_rgb(0xe8, 0xb2, 0x3a);
pub const OB_MAGENTA: Color32 = Color32::from_rgb(0xc2, 0x5b, 0xc0);

/// The thread colours mods get, in load order: the four obelisk colours first.
pub const THREADS: [Color32; 8] = [
    OB_BLUE,
    OB_SILVER,
    OB_GOLD,
    OB_MAGENTA,
    TEAL,
    Color32::from_rgb(0xd0, 0x7f, 0x45), // amber
    SAGE,
    VIOLET,
];

pub fn thread(i: usize) -> Color32 {
    THREADS[i % THREADS.len()]
}

pub fn heading() -> FontFamily {
    FontFamily::Name("heading".into())
}

pub fn bold() -> FontFamily {
    FontFamily::Name("bold".into())
}

pub fn apply(ctx: &egui::Context) {
    let mut fonts = FontDefinitions::default();
    fonts.font_data.insert("alegreya".into(), Arc::new(FontData::from_static(include_bytes!("../assets/AlegreyaSans-Regular.ttf"))));
    fonts.font_data.insert("alegreya-bold".into(), Arc::new(FontData::from_static(include_bytes!("../assets/AlegreyaSans-Bold.ttf"))));
    fonts.font_data.insert("cinzel".into(), Arc::new(FontData::from_static(include_bytes!("../assets/Cinzel-SemiBold.ttf"))));
    // our fonts first; egui's own stay behind them for symbols they lack
    fonts.families.get_mut(&FontFamily::Proportional).unwrap().insert(0, "alegreya".into());
    let fallback = fonts.families[&FontFamily::Proportional].clone();
    let mut h = vec!["cinzel".to_string()];
    h.extend(fallback.iter().cloned());
    fonts.families.insert(heading(), h);
    let mut b = vec!["alegreya-bold".to_string()];
    b.extend(fallback.iter().cloned());
    fonts.families.insert(bold(), b);
    ctx.set_fonts(fonts);

    let mut style = (*ctx.style()).clone();
    style.text_styles = [
        (TextStyle::Heading, FontId::new(26.0, heading())),
        (TextStyle::Body, FontId::new(17.0, FontFamily::Proportional)),
        (TextStyle::Button, FontId::new(17.0, FontFamily::Proportional)),
        (TextStyle::Small, FontId::new(14.0, FontFamily::Proportional)),
        (TextStyle::Monospace, FontId::new(15.0, FontFamily::Monospace)),
    ]
    .into();
    style.spacing.item_spacing = egui::vec2(10.0, 8.0);
    style.spacing.button_padding = egui::vec2(14.0, 6.0);
    style.spacing.interact_size.y = 30.0;

    let mut v = egui::Visuals::dark();
    v.override_text_color = Some(PARCH);
    v.panel_fill = NIGHT;
    v.window_fill = PANEL;
    v.extreme_bg_color = DEEP;
    v.faint_bg_color = PANEL;
    v.hyperlink_color = TEAL;
    v.selection.bg_fill = GOLD;
    v.selection.stroke = Stroke::new(1.0_f32, DEEP);
    v.window_stroke = Stroke::new(1.0_f32, GOLD.gamma_multiply(0.5));
    let r = egui::CornerRadius::same(8);
    for (w, fill, stroke) in [
        (&mut v.widgets.noninteractive, PANEL, Stroke::new(1.0_f32, PANEL_HI)),
        (&mut v.widgets.inactive, PANEL_HI, Stroke::new(1.0_f32, GOLD.gamma_multiply(0.35))),
        (&mut v.widgets.hovered, Color32::from_rgb(0x36, 0x42, 0x6b), Stroke::new(1.0_f32, GOLD)),
        (&mut v.widgets.active, GOLD, Stroke::new(1.0_f32, GOLD)),
        (&mut v.widgets.open, PANEL_HI, Stroke::new(1.0_f32, GOLD)),
    ] {
        w.bg_fill = fill;
        w.weak_bg_fill = fill;
        w.bg_stroke = stroke;
        w.corner_radius = r;
        w.fg_stroke = Stroke::new(1.0_f32, PARCH);
    }
    v.widgets.active.fg_stroke = Stroke::new(1.0_f32, DEEP);
    style.visuals = v;
    ctx.set_style(style);
}
