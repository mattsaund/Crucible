// SPDX-License-Identifier: MIT
//! Pictures: the ones attached to a prompt, made small enough to send, and
//! the ones looked at here, drawn in blocks.
//!
//! What is sent is what the app sends (forSending in ui/attach.js): a picture
//! already small and in a format every provider takes as it is, and anything
//! else shrunk. A photograph from a camera was sent whole before this, which a
//! provider refuses and a model on this machine takes minutes to read.

use crate::theme;
use base64::engine::general_purpose::STANDARD;
use base64::Engine as _;
use image::codecs::jpeg::JpegEncoder;
use image::imageops::FilterType;
use image::{DynamicImage, ImageDecoder, ImageEncoder, ImageReader, RgbaImage};
use ratatui::style::{Color, Style};
use ratatui::text::{Line, Span};
use std::io::Cursor;

/// The longest side a picture is sent at, and the most bytes. 1568 pixels is
/// the size past which Claude shrinks a picture itself, and five megabytes is
/// the most it takes at all.
const SIDE: u32 = 1568;
const BYTES: usize = 3_670_016;

/// A picture as `submit` takes it.
#[derive(Debug, PartialEq)]
pub struct Sent {
    pub mime: String,
    pub data: String,
}

fn unreadable<E>(_: E) -> String {
    "it could not be read as a picture".to_string()
}

/// What reads a picture can trip over one that was made to trip it, or was
/// cut short on its way here. That is a picture that cannot be read, and not
/// one that is waited for forever.
fn guarded<T>(work: impl FnOnce() -> Result<T, String> + std::panic::UnwindSafe) -> Result<T, String> {
    std::panic::catch_unwind(work).unwrap_or_else(|tripped| Err(unreadable(tripped)))
}

/// The most a picture may come to once it is unpacked. A small file can say
/// it is a very large one.
const UNPACKED: u64 = 1 << 30;

/// The picture in `raw`, the way up it was taken.
fn decode(raw: &[u8]) -> Result<DynamicImage, String> {
    let mut decoder = ImageReader::new(Cursor::new(raw)).with_guessed_format().map_err(unreadable)?.into_decoder().map_err(unreadable)?;
    if decoder.total_bytes() > UNPACKED {
        return Err("it is too large".to_string());
    }
    // A phone writes a picture on its side and says so beside it. Encoded
    // again, what was beside it is gone.
    let turned = decoder.orientation().map_err(unreadable)?;
    let mut picture = DynamicImage::from_decoder(decoder).map_err(unreadable)?;
    picture.apply_orientation(turned);
    Ok(picture)
}

/// `picture` on `under`, with nothing left to see through.
fn flat(picture: &DynamicImage, under: [u8; 3]) -> RgbaImage {
    let mut out = picture.to_rgba8();
    for pixel in out.pixels_mut() {
        let alpha = u32::from(pixel[3]);
        for (channel, below) in pixel.0.iter_mut().zip(under) {
            *channel = ((u32::from(*channel) * alpha + u32::from(below) * (255 - alpha)) / 255) as u8;
        }
        pixel[3] = 255;
    }
    out
}

/// The picture in `data`, as base64, made ready to send.
pub fn for_sending(mime: &str, data: &str) -> Result<Sent, String> {
    guarded(|| shrunk(mime, data))
}

fn shrunk(mime: &str, data: &str) -> Result<Sent, String> {
    let raw = STANDARD.decode(data).map_err(unreadable)?;
    let taken = ["image/png", "image/jpeg", "image/gif", "image/webp"].contains(&mime);
    let (w, h) = ImageReader::new(Cursor::new(&raw)).with_guessed_format().map_err(unreadable)?.into_dimensions().map_err(unreadable)?;
    if taken && w.max(h) <= SIDE && raw.len() <= BYTES {
        return Ok(Sent { mime: mime.to_string(), data: data.to_string() });
    }
    let mut picture = decode(&raw)?;
    if w.max(h) > SIDE {
        picture = picture.resize(SIDE, SIDE, FilterType::Triangle);
    }
    // A JPEG has no transparency, and what was transparent comes out black.
    let solid = DynamicImage::ImageRgba8(flat(&picture, [255; 3])).to_rgb8();
    let mut jpeg = Vec::new();
    JpegEncoder::new_with_quality(&mut jpeg, 86).encode_image(&solid).map_err(unreadable)?;
    // A screenshot is sharper as a PNG, and a photograph far smaller as a
    // JPEG. Which one this is shows in which comes out smaller.
    if mime == "image/png" {
        let mut png = Vec::new();
        let rgba = picture.to_rgba8();
        let encoded = image::codecs::png::PngEncoder::new(&mut png).write_image(&rgba, rgba.width(), rgba.height(), image::ExtendedColorType::Rgba8);
        if encoded.is_ok() && png.len() * 2 < jpeg.len() * 3 && png.len() <= BYTES {
            return Ok(Sent { mime: "image/png".into(), data: STANDARD.encode(&png) });
        }
    }
    Ok(Sent { mime: "image/jpeg".into(), data: STANDARD.encode(&jpeg) })
}

/// A picture read once, to be drawn at whatever size there is room for.
pub struct Picture {
    picture: DynamicImage,
    pub size: (u32, u32),
}

impl Picture {
    pub fn read(raw: &[u8]) -> Result<Picture, String> {
        let picture = guarded(|| decode(raw))?;
        let size = (picture.width(), picture.height());
        // Kept no larger than any terminal shows, so that a new width is
        // drawn from something small.
        let picture = if size.0.max(size.1) > 1024 { picture.resize(1024, 1024, FilterType::Triangle) } else { picture };
        Ok(Picture { picture, size })
    }

    /// Two pixels to a cell, one over the other: the upper as the letter's
    /// color and the lower as what is behind it.
    pub fn rows(&self, cols: usize, rows: usize) -> Vec<Line<'static>> {
        let (cols, rows) = (cols.clamp(1, 400) as u32, rows.clamp(1, 200) as u32);
        let scale = (f64::from(cols) / f64::from(self.picture.width().max(1))).min(f64::from(rows * 2) / f64::from(self.picture.height().max(1))).min(4.0);
        let w = ((f64::from(self.picture.width()) * scale).round() as u32).max(1);
        let h = ((f64::from(self.picture.height()) * scale).round() as u32).max(1);
        let filter = if scale > 1.0 { FilterType::Nearest } else { FilterType::Triangle };
        let under = if theme::is_light() { [255, 255, 255] } else { [8, 8, 10] };
        let small = flat(&self.picture.resize_exact(w, h, filter), under);
        let color = |x: u32, y: u32| small.get_pixel_checked(x, y).map_or(Color::Rgb(under[0], under[1], under[2]), |c| Color::Rgb(c[0], c[1], c[2]));
        (0..h.div_ceil(2))
            .map(|row| {
                let mut spans: Vec<Span<'static>> = Vec::new();
                for x in 0..w {
                    let style = Style::default().fg(color(x, row * 2)).bg(color(x, row * 2 + 1));
                    match spans.last_mut() {
                        Some(last) if last.style == style => last.content.to_mut().push('▀'),
                        _ => spans.push(Span::styled("▀", style)),
                    }
                }
                Line::from(spans)
            })
            .collect()
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::text::line_width;

    /// A picture that does not compress to nothing, so its size means something.
    fn noise(w: u32, h: u32) -> DynamicImage {
        let mut seed = 7u32;
        DynamicImage::ImageRgb8(image::RgbImage::from_fn(w, h, |_, _| {
            seed = seed.wrapping_mul(1_664_525).wrapping_add(1_013_904_223);
            image::Rgb([(seed >> 24) as u8, (seed >> 16) as u8, (seed >> 8) as u8])
        }))
    }

    fn encoded(picture: &DynamicImage, format: image::ImageFormat) -> String {
        let mut out = Cursor::new(Vec::new());
        picture.write_to(&mut out, format).unwrap();
        STANDARD.encode(out.into_inner())
    }

    fn size_of(sent: &Sent) -> (u32, u32) {
        let raw = STANDARD.decode(&sent.data).unwrap();
        ImageReader::new(Cursor::new(raw)).with_guessed_format().unwrap().into_dimensions().unwrap()
    }

    #[test]
    fn a_small_picture_is_sent_as_it_is() {
        let data = encoded(&noise(40, 30), image::ImageFormat::Png);
        assert_eq!(for_sending("image/png", &data).unwrap(), Sent { mime: "image/png".into(), data });
    }

    #[test]
    fn a_photograph_is_shrunk_to_a_jpeg() {
        let data = encoded(&noise(3000, 1500), image::ImageFormat::Jpeg);
        let sent = for_sending("image/jpeg", &data).unwrap();
        assert_eq!(sent.mime, "image/jpeg");
        assert_eq!(size_of(&sent), (1568, 784));
        assert!(sent.data.len() < data.len());
    }

    #[test]
    fn a_screenshot_stays_a_png() {
        let flat = DynamicImage::ImageRgb8(image::RgbImage::from_fn(2400, 1200, |x, _| if x % 300 < 20 { image::Rgb([255, 135, 0]) } else { image::Rgb([8, 8, 10]) }));
        let sent = for_sending("image/png", &encoded(&flat, image::ImageFormat::Png)).unwrap();
        assert_eq!((sent.mime.as_str(), size_of(&sent)), ("image/png", (1568, 784)));
        // One that is all noise is not worth the bytes as one.
        let sent = for_sending("image/png", &encoded(&noise(2000, 2000), image::ImageFormat::Png)).unwrap();
        assert_eq!(sent.mime, "image/jpeg");
    }

    #[test]
    fn a_format_nobody_takes_is_made_into_one_they_do() {
        let sent = for_sending("image/bmp", &encoded(&noise(20, 20), image::ImageFormat::Bmp)).unwrap();
        assert_eq!(sent.mime, "image/jpeg");
        assert!(for_sending("image/png", &STANDARD.encode(b"not a picture")).is_err());
        assert!(for_sending("image/png", "not base64").is_err());
    }

    #[test]
    fn what_was_clear_comes_out_white_and_not_black() {
        let clear = DynamicImage::ImageRgba8(RgbaImage::from_pixel(1700, 10, image::Rgba([0, 0, 0, 0])));
        let mut out = Cursor::new(Vec::new());
        clear.write_to(&mut out, image::ImageFormat::Bmp).ok();
        assert_eq!(flat(&clear, [255; 3]).get_pixel(5, 5).0, [255, 255, 255, 255]);
    }

    #[test]
    fn a_picture_is_drawn_in_the_room_there_is() {
        let mut raw = Cursor::new(Vec::new());
        noise(300, 100).write_to(&mut raw, image::ImageFormat::Png).unwrap();
        let picture = Picture::read(&raw.into_inner()).unwrap();
        assert_eq!(picture.size, (300, 100));
        let rows = picture.rows(60, 40);
        assert_eq!((rows.len(), line_width(&rows[0].spans)), (10, 60));
        let rows = picture.rows(200, 5);
        assert_eq!((rows.len(), line_width(&rows[0].spans)), (5, 30));
        assert!(picture.rows(1, 1).len() == 1);
    }
}
