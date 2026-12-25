//! D5100 transport rows start at the requested active Y. X still includes optical black.
const STRIDE: usize = 9984;
const WIDTH: usize = 4928;
const HEIGHT: usize = 3264;

// Calibration constants (synced with tools/shutter_timing.py)
const LINE_US: f64 = 29.0;
const T0_US: f64 = 0.0;
const FRAME_LINES: u32 = 3450;
const MIN_LINES: u32 = 8;

fn unpack(rows: &[u8], x: usize, w: usize, h: usize, output: &mut [u16]) -> bool {
    if w == 0
        || h == 0
        || w > WIDTH
        || h > HEIGHT
        || x > WIDTH - w
        || rows.len() != h * STRIDE
        || output.len() != w * h
    {
        return false;
    }
    let first = (x + 8) * 2;
    for (row, dst) in rows.chunks_exact(STRIDE).zip(output.chunks_exact_mut(w)) {
        for (sample, pixel) in row[first..first + w * 2].chunks_exact(2).zip(dst) {
            *pixel = u16::from_be_bytes([sample[0], sample[1]]) & 0x3fff;
        }
    }
    true
}

/// # Safety
/// The USB adapter supplies separate valid slices for the duration of the call.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn frelit_unpack(
    raw: *const u8,
    len: usize,
    x: usize,
    width: usize,
    height: usize,
    out: *mut u16,
    count: usize,
) -> bool {
    if raw.is_null() || out.is_null() || len > STRIDE * HEIGHT || count > WIDTH * HEIGHT {
        return false;
    }
    unsafe {
        unpack(
            std::slice::from_raw_parts(raw, len),
            x,
            width,
            height,
            std::slice::from_raw_parts_mut(out, count),
        )
    }
}

#[unsafe(no_mangle)]
pub extern "C" fn frelit_gain(value: i32) -> u32 {
    (value.clamp(0, 300) * 120 / 300) as u32
}

#[unsafe(no_mangle)]
pub extern "C" fn frelit_temperature(value: u32) -> f64 {
    ((22.0 + (480.0 - f64::from(value)) * 33.0 / 233.0).clamp(-10.0, 80.0) * 10.0).round() / 10.0
}

/// Computes the D5100 rolling-shutter register packet and hold duration.
#[unsafe(no_mangle)]
pub extern "C" fn frelit_shutter(seconds: f64, actual: &mut f64, hold: &mut u32) -> u32 {
    *actual = 0.0;
    *hold = 0;
    if !(0.0..=3600.0).contains(&seconds) {
        return 0;
    }
    let raw_lines = ((seconds * 1e6 - T0_US) / LINE_US + 0.5).floor();
    let lines = (raw_lines.max(f64::from(MIN_LINES))) as u32;
    let blocks = if seconds < 0.4 {
        0
    } else {
        lines.saturating_sub(3 * FRAME_LINES - 1).div_ceil(1000)
    };
    let short = lines - 1000 * blocks;
    let mut frames = short / FRAME_LINES;
    let fine = match short % FRAME_LINES {
        0..=3 => {
            frames -= 1;
            FRAME_LINES - 1
        }
        4..=7 => MIN_LINES,
        n => n,
    };
    let eff_lines = f64::from(blocks * 1000 + frames * FRAME_LINES + fine);
    *actual = (eff_lines * LINE_US + T0_US) / 1e6;
    *hold = (f64::from(blocks) * LINE_US + 0.5).floor() as u32;
    (u32::from((frames as u16).swap_bytes()) << 16)
        | u32::from(((FRAME_LINES - fine) as u16).swap_bytes())
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::fs;
    use std::path::Path;

    fn extract_field<'a>(obj: &'a str, key: &str) -> Option<&'a str> {
        let needle = format!("\"{key}\"");
        let pos = obj.find(&needle)?;
        let colon = obj[pos + needle.len()..].find(':')? + pos + needle.len() + 1;
        let rest = obj[colon..].trim_start();
        let end = rest.find([',', '}', '\r', '\n']).unwrap_or(rest.len());
        Some(rest[..end].trim())
    }

    #[test]
    fn stride_offset_and_mask() {
        let mut rows = vec![0; 2 * STRIDE];
        rows[20..24].copy_from_slice(&[0xff, 0xff, 0, 1]);
        rows[STRIDE + 20..STRIDE + 24].copy_from_slice(&[0x12, 0x34, 0x80, 0]);
        let mut dst = [0; 4];
        assert!(unpack(&rows, 2, 2, 2, &mut dst));
        assert_eq!(dst, [16383, 1, 4660, 0]);
        assert!(!unpack(&rows[..rows.len() - 1], 2, 2, 2, &mut dst));
        assert!(!unpack(&rows, WIDTH - 1, 2, 2, &mut dst));
        assert!(!unpack(&rows, 0, 2, 2, &mut dst[..3]));
    }

    #[test]
    fn full_field() {
        let mut rows = vec![0; STRIDE * HEIGHT];
        let end = (HEIGHT - 1) * STRIDE + (WIDTH + 7) * 2;
        rows[end..end + 2].copy_from_slice(&[0x27, 0xef]);
        let mut dst = vec![0; WIDTH * HEIGHT];
        assert!(unpack(&rows, 0, WIDTH, HEIGHT, &mut dst));
        assert_eq!(dst.last(), Some(&0x27ef));
    }

    #[test]
    fn shutter_matches_golden_table() {
        // Always check core boundary points even when built standalone outside FReLIT-D5100-Main.
        let (mut actual, mut hold) = (0.0, 0);
        for (sec, us, exp_hold) in [
            (0.0, 232, 0),
            (0.00025, 261, 0),
            (0.10005, 100021, 0),
            (0.100166, 100282, 0),
            (0.3999, 399910, 0),
            (0.4, 399997, 116),
            (1.0, 1000007, 725),
            (30.0, 30000007, 29725),
            (3600.0, 3599999999, 3599712),
        ] {
            assert_ne!(frelit_shutter(sec, &mut actual, &mut hold), 0);
            assert_eq!((actual * 1e6).round() as u64, us);
            assert_eq!(hold, exp_hold);
        }

        let path = Path::new("../tests/shutter_golden.json");
        if !path.is_file() {
            return;
        }
        let text = fs::read_to_string(path).expect("read ../tests/shutter_golden.json");
        let cases_pos = text.find("\"cases\"").expect("cases array");
        let mut slice = &text[cases_pos..];
        let mut checked = 0usize;

        while let Some(ob) = slice.find('{') {
            let rest = &slice[ob..];
            let cb = rest.find('}').expect("closing brace");
            let obj = &rest[..=cb];
            slice = &rest[cb + 1..];

            let req: f64 = extract_field(obj, "requested").unwrap().parse().unwrap();
            let valid = extract_field(obj, "valid").unwrap() == "true";
            let exp_pkt: u32 = extract_field(obj, "packet").unwrap().parse().unwrap();
            let exp_hold: u32 = extract_field(obj, "hold_ms").unwrap().parse().unwrap();
            let exp_sec: f64 = extract_field(obj, "seconds").unwrap().parse().unwrap();

            let (mut actual, mut hold) = (0.0, 0);
            let pkt = frelit_shutter(req, &mut actual, &mut hold);
            if !valid {
                assert_eq!(pkt, 0, "expected invalid req={req}");
            } else {
                assert_eq!(pkt, exp_pkt, "packet mismatch for req={req}");
                assert_eq!(hold, exp_hold, "hold_ms mismatch for req={req}");
                assert!(
                    (actual - exp_sec).abs() < 1e-9,
                    "seconds mismatch for req={req}: got {actual} exp {exp_sec}"
                );
            }
            checked += 1;
        }
        assert!(checked >= 34, "expected >= 34 golden cases, checked {checked}");
    }

    #[test]
    fn shutter_nan_and_bounds() {
        let (mut actual, mut hold) = (0.0, 0);
        for sec in [f64::NAN, -0.1, 3600.1] {
            assert_eq!(frelit_shutter(sec, &mut actual, &mut hold), 0);
        }
    }

    #[test]
    fn telemetry() {
        assert_eq!(
            [frelit_gain(-1), frelit_gain(100), frelit_gain(300)],
            [0, 40, 120]
        );
        assert_eq!(frelit_temperature(480), 22.0);
    }
}
