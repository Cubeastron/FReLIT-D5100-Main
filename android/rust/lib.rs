//! D5100 transport rows start at the requested active Y. X still includes optical black.
const STRIDE: usize = 9984;
const WIDTH: usize = 4928;
const HEIGHT: usize = 3264;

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

/// FReLIT 1.3.0 uses 29 us lines, with a reserved gap at each frame boundary.
#[unsafe(no_mangle)]
pub extern "C" fn frelit_shutter(seconds: f64, actual: &mut f64, hold: &mut u32) -> u32 {
    *actual = 0.0;
    *hold = 0;
    if !(0.0..=3600.0).contains(&seconds) {
        return 0;
    }
    const FRAME: u32 = 3450;
    let lines = ((seconds * 1e6 / 29.0).round() as u32).max(8);
    let blocks = if seconds < 0.4 {
        0
    } else {
        (lines - (3 * FRAME - 1)).div_ceil(1000)
    };
    let short = lines - 1000 * blocks;
    let mut frames = short / FRAME;
    let fine = match short % FRAME {
        0..=3 => {
            frames -= 1;
            FRAME - 1
        }
        4..=7 => 8,
        n => n,
    };
    *actual = f64::from(blocks * 1000 + frames * FRAME + fine) * 29.0 / 1e6;
    *hold = blocks * 29;
    (u32::from((frames as u16).swap_bytes()) << 16)
        | u32::from(((FRAME - fine) as u16).swap_bytes())
}

#[cfg(test)]
mod tests {
    use super::*;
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
    fn shutter_boundaries() {
        let (mut actual, mut hold) = (0.0, 0);
        for (sec, us) in [
            (0.0, 232),
            (0.00025, 261),
            (0.10005, 100021),
            (0.100166, 100282),
        ] {
            assert_ne!(frelit_shutter(sec, &mut actual, &mut hold), 0);
            assert_eq!((actual * 1e6).round() as u32, us);
            assert_eq!(hold, 0);
        }
        for sec in [0.4, 1.0, 30.0, 3600.0] {
            assert_ne!(frelit_shutter(sec, &mut actual, &mut hold), 0);
            assert!((actual - sec).abs() < 0.00025 && hold > 0);
        }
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
