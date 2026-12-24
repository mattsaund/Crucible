// SPDX-License-Identifier: MIT
//! The app's palette, for a terminal. Orange is where to look.

use ratatui::buffer::Buffer;
use ratatui::style::{Color, Modifier, Style};
use std::cell::Cell;

#[derive(Clone, Copy)]
pub struct Palette {
    pub raised: Color,
    pub hover: Color,
    pub edge: Color,
    pub flame: Color,
    pub lit: Color,
    pub error: Color,
    pub good: Color,
    pub text: Color,
    pub dim: Color,
    pub faint: Color,
    pub ink: Color,
    pub add: Color,
    pub del: Color,
    pub add_bg: Color,
    pub del_bg: Color,
    pub code_bg: Color,
    /// A comment in code.
    pub comment: Color,
}

const fn rgb(v: u32) -> Color {
    Color::Rgb((v >> 16) as u8, (v >> 8) as u8, v as u8)
}

const DARK: Palette = Palette {
    raised: rgb(0x16161A),
    hover: rgb(0x26262C),
    edge: rgb(0x3A3A40),
    flame: rgb(0xFF8700),
    lit: rgb(0xFFAF00),
    error: rgb(0xFF5F5F),
    good: rgb(0x7EC699),
    text: rgb(0xECECEC),
    dim: rgb(0x8C8C92),
    faint: rgb(0x5A5A60),
    ink: rgb(0x08080A),
    add: rgb(0x7EC699),
    del: rgb(0xE5847B),
    add_bg: rgb(0x12301F),
    del_bg: rgb(0x3A1A18),
    code_bg: rgb(0x141417),
    comment: rgb(0x6E6E76),
};

const LIGHT: Palette = Palette {
    raised: rgb(0xF2F2F4),
    hover: rgb(0xE4E4E8),
    edge: rgb(0xC4C4CA),
    flame: rgb(0xC85A00),
    lit: rgb(0xA85000),
    error: rgb(0xC62828),
    good: rgb(0x2E7D4F),
    text: rgb(0x1C1C20),
    dim: rgb(0x5C5C64),
    faint: rgb(0x8E8E96),
    ink: rgb(0xFFFFFF),
    add: rgb(0x1E7A45),
    del: rgb(0xB3362B),
    add_bg: rgb(0xDDF3E4),
    del_bg: rgb(0xFBE3E0),
    code_bg: rgb(0xF6F6F8),
    comment: rgb(0x7A7A82),
};

impl Palette {
    /// The same on a terminal whose window is another color: what is quiet,
    /// raised or behind a change is as far from it as it is from the app's
    /// own. On Konsole's gray, the band of the row chosen was the color of
    /// the window, and a menu was darker than what it was over.
    fn on(self, window: [u8; 3]) -> Palette {
        let Color::Rgb(r, g, b) = self.ink else { return self };
        let own = [r, g, b];
        let moved = |color: Color| -> Color {
            let Color::Rgb(r, g, b) = color else { return color };
            let [r, g, b] = [(r, 0), (g, 1), (b, 2)].map(|(v, i)| {
                let share = |v: u8, there: u8, own: u8| (u16::from(v) * u16::from(there) / u16::from(own)) as u8;
                if own[i] == 255 {
                    share(v, window[i], 255)
                } else {
                    // The same part of the way from the window to white. One
                    // darker than the app's is as good as the app's.
                    255 - share(255 - v, 255 - window[i].max(own[i]), 255 - own[i])
                }
            });
            Color::Rgb(r, g, b)
        };
        Palette {
            raised: moved(self.raised),
            hover: moved(self.hover),
            edge: moved(self.edge),
            dim: moved(self.dim),
            faint: moved(self.faint),
            add_bg: moved(self.add_bg),
            del_bg: moved(self.del_bg),
            code_bg: moved(self.code_bg),
            comment: moved(self.comment),
            ..self
        }
    }
}

/// The terminal's own window: whether it is a light one, and its color where
/// it says.
#[derive(Clone, Copy, Default)]
pub struct Window {
    pub light: bool,
    pub color: Option<[u8; 3]>,
}

impl Window {
    pub fn of(color: [u8; 3]) -> Window {
        let [r, g, b] = color.map(f64::from);
        Window { light: 0.2126 * r + 0.7152 * g + 0.0722 * b > 127.5, color: Some(color) }
    }
}

#[derive(Clone, Copy)]
struct Look {
    window: Window,
    light: bool,
    palette: Palette,
}

thread_local! {
    /// How everything is drawn now, by the one thread that draws.
    static LOOK: Cell<Look> = const { Cell::new(Look { window: Window { light: false, color: None }, light: false, palette: DARK }) };
}

/// What the terminal's window turned out to be. Before anything is drawn.
pub fn begin(window: Window) {
    LOOK.set(Look { window, ..LOOK.get() });
    choose("");
}

/// Draw everything in the "light" theme from now on, in the "dark" one, or in
/// whichever goes with the terminal. True when that is another than it was.
pub fn choose(theme: &str) -> bool {
    let Look { window, light: before, .. } = LOOK.get();
    let light = match theme {
        "light" => true,
        "dark" => false,
        _ => window.light,
    };
    let own = if light { LIGHT } else { DARK };
    // The other one's window is painted, in its own color: see paint().
    let palette = window.color.filter(|_| light == window.light).map_or(own, |color| own.on(color));
    LOOK.set(Look { window, light, palette });
    light != before
}

pub fn is_light() -> bool {
    LOOK.get().light
}

/// The color of the window everything is drawn on, as far as it is known.
pub fn window() -> [u8; 3] {
    let look = LOOK.get();
    match (look.window.color, look.palette.ink) {
        (Some(color), _) if look.light == look.window.light => color,
        (_, Color::Rgb(r, g, b)) => [r, g, b],
        _ => [0; 3],
    }
}

/// Everything in the frame that was left to the terminal's own colors, for a
/// theme that is not the terminal's: dark words on a dark window are not
/// there to be read.
pub fn paint(buffer: &mut Buffer) {
    let look = LOOK.get();
    if look.light == look.window.light {
        return;
    }
    for cell in &mut buffer.content {
        if cell.bg == Color::Reset {
            // The color of words on a band is that of the window under it.
            cell.bg = p().ink;
        }
        if cell.fg == Color::Reset {
            cell.fg = p().text;
        }
    }
}

pub fn p() -> Palette {
    LOOK.get().palette
}

pub fn fg(color: Color) -> Style {
    Style::default().fg(color)
}
pub fn text() -> Style {
    fg(p().text)
}
pub fn dim() -> Style {
    fg(p().dim)
}
pub fn faint() -> Style {
    fg(p().faint)
}
pub fn flame() -> Style {
    fg(p().flame)
}
pub fn lit() -> Style {
    fg(p().lit)
}
pub fn bad() -> Style {
    fg(p().error)
}
pub fn good() -> Style {
    fg(p().good)
}
pub fn bold(style: Style) -> Style {
    style.add_modifier(Modifier::BOLD)
}
/// Whether this terminal draws 24-bit color. Apple's Terminal does not, and
/// reads the codes for it as something else entirely.
pub fn truecolor() -> bool {
    let var = |name: &str| std::env::var(name).unwrap_or_default().to_lowercase();
    if var("TERM_PROGRAM") == "apple_terminal" {
        return false;
    }
    let colorterm = var("COLORTERM");
    if colorterm.contains("truecolor") || colorterm.contains("24bit") {
        return true;
    }
    let term = var("TERM");
    ["kitty", "alacritty", "wezterm", "ghostty", "foot", "konsole", "direct"].iter().any(|t| term.contains(t))
        || ["iterm.app", "wezterm", "vscode", "ghostty", "tabby", "hyper"].contains(&var("TERM_PROGRAM").as_str())
        || std::env::var_os("KONSOLE_VERSION").is_some()
        || std::env::var_os("WT_SESSION").is_some()
        || var("VTE_VERSION").parse::<u32>().is_ok_and(|v| v >= 3600)
}

fn nearest(color: Color) -> Color {
    let Color::Rgb(r, g, b) = color else { return color };
    let cube = |v: u8| -> u8 {
        if v < 48 {
            0
        } else if v < 115 {
            1
        } else {
            (v - 35) / 40
        }
    };
    let level = |n: u8| -> i32 {
        if n == 0 {
            0
        } else {
            55 + 40 * n as i32
        }
    };
    let (cr, cg, cb) = (cube(r), cube(g), cube(b));
    let distance = |x: i32, y: i32, z: i32| {
        (r as i32 - x).pow(2) + (g as i32 - y).pow(2) + (b as i32 - z).pow(2)
    };
    let in_cube = distance(level(cr), level(cg), level(cb));
    let average = (r as i32 + g as i32 + b as i32) / 3;
    let step = ((average - 8).max(0) / 10).min(23);
    let grey = 8 + step * 10;
    if distance(grey, grey, grey) < in_cube {
        Color::Indexed(232 + step as u8)
    } else {
        Color::Indexed(16 + 36 * cr + 6 * cg + cb)
    }
}

/// Every color in the frame, as the nearest of the 256 this terminal has.
pub fn downgrade(buffer: &mut Buffer) {
    for cell in &mut buffer.content {
        cell.fg = nearest(cell.fg);
        cell.bg = nearest(cell.bg);
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    /// How far apart two colors are to the eye, as the web's rules for it
    /// measure it: 1 for the same color, 21 for black on white.
    fn contrast(a: Color, b: Color) -> f64 {
        let light = |color: Color| {
            let Color::Rgb(r, g, b) = color else { panic!("a color of the terminal's own") };
            let [r, g, b] = [r, g, b].map(|v| f64::from(v) / 255.0).map(|v| if v <= 0.04045 { v / 12.92 } else { ((v + 0.055) / 1.055).powf(2.4) });
            0.2126 * r + 0.7152 * g + 0.0722 * b + 0.05
        };
        let (a, b) = (light(a), light(b));
        a.max(b) / a.min(b)
    }

    #[test]
    fn what_is_quiet_or_raised_shows_on_any_window() {
        // Konsole's, a black one, Solarized, Dracula, Gruvbox and an indigo,
        // then white, Konsole's light one and Solarized's.
        let dark = [[0x23, 0x26, 0x27], [0, 0, 0], [0, 0x2B, 0x36], [0x28, 0x2A, 0x36], [0x28, 0x28, 0x28], [8, 5, 43]];
        let light = [[255, 255, 255], [0xEF, 0xF0, 0xF1], [0xFD, 0xF6, 0xE3]];
        for (own, windows) in [(DARK, &dark[..]), (LIGHT, &light[..])] {
            for &window in windows {
                let on = own.on(window);
                let window = Color::Rgb(window[0], window[1], window[2]);
                let parts = |p: &Palette| [p.raised, p.hover, p.edge, p.faint, p.dim, p.comment, p.code_bg, p.add_bg, p.del_bg];
                for (i, (here, there)) in parts(&own).into_iter().zip(parts(&on)).enumerate() {
                    let (designed, got) = (contrast(here, own.ink), contrast(there, window));
                    assert!(got > 1.0 + (designed - 1.0) * 0.75, "{i} on {window:?}: {got:.2}, and {designed:.2} on the app's");
                }
                // The words on a band are still words.
                assert!(contrast(on.text, on.hover) > 7.0 && contrast(on.dim, on.raised) > 3.5, "{window:?}");
            }
        }
        // The app's own window changes nothing.
        assert_eq!(DARK.on([8, 8, 10]).hover, DARK.hover);
        assert_eq!(DARK.on([0, 0, 0]).faint, DARK.faint, "nor does a darker one");
        assert_eq!(LIGHT.on([255, 255, 255]).edge, LIGHT.edge);
    }

    #[test]
    fn a_theme_that_is_not_the_terminals_brings_its_window() {
        begin(Window { light: false, color: Some([0x23, 0x26, 0x27]) });
        assert!(!is_light() && window() == [0x23, 0x26, 0x27]);
        assert_ne!(p().hover, DARK.hover);
        assert!(!choose("dark"), "it is that already");
        assert!(choose("light"));
        assert!(is_light() && window() == [255, 255, 255]);
        assert_eq!(p().hover, LIGHT.hover);
        let mut frame = Buffer::empty(ratatui::layout::Rect::new(0, 0, 1, 1));
        paint(&mut frame);
        assert_eq!((frame[(0, 0)].bg, frame[(0, 0)].fg), (LIGHT.ink, LIGHT.text));
        assert!(choose("system"));
        let mut frame = Buffer::empty(ratatui::layout::Rect::new(0, 0, 1, 1));
        paint(&mut frame);
        assert_eq!(frame[(0, 0)].bg, Color::Reset, "the terminal's own");
    }
}
