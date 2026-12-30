//! Bake only the bundled monitor artwork. Keep application icons, clipboard
//! previews and actual desktop content out of the theme's color transform.
use std::{
    env,
    fs::File,
    io::{BufReader, BufWriter},
    path::PathBuf,
};

fn main() {
    let out = PathBuf::from(env::var_os("OUT_DIR").unwrap());
    // Match the approved CSS saturate(.19) hue-rotate(29deg) brightness(1.09).
    let (sin, cos) = 29f32.to_radians().sin_cos();
    for name in ["panorama", "wall0", "wall1", "wall2", "wall3", "wall4"] {
        let path = format!("assets/{name}.png");
        println!("cargo:rerun-if-changed={path}");
        let decoder = png::Decoder::new(BufReader::new(File::open(path).unwrap()));
        let mut reader = decoder.read_info().unwrap();
        let mut bytes = vec![0; reader.output_buffer_size().unwrap()];
        let info = reader.next_frame(&mut bytes).unwrap();
        assert_eq!(info.color_type, png::ColorType::Rgba);
        assert_eq!(info.bit_depth, png::BitDepth::Eight);
        for pixel in bytes[..info.buffer_size()].chunks_exact_mut(4) {
            let [r, g, b] = [pixel[0], pixel[1], pixel[2]].map(f32::from);
            let y = 0.213 * r + 0.715 * g + 0.072 * b;
            let hue = [b - y, 0.143 * r + 0.140 * g - 0.283 * b, y - r];
            for ((channel, source), turn) in pixel.iter_mut().zip([r, g, b]).zip(hue) {
                *channel = (1.09 * (y + 0.19 * (cos * (source - y) + sin * turn))).round() as u8;
            }
        }
        let file = File::create(out.join(format!("{name}.png"))).unwrap();
        let mut encoder = png::Encoder::new(BufWriter::new(file), info.width, info.height);
        encoder.set_color(info.color_type);
        encoder.set_compression(png::Compression::Fast);
        let mut writer = encoder.write_header().unwrap();
        writer
            .write_image_data(&bytes[..info.buffer_size()])
            .unwrap();
        writer.finish().unwrap();
    }
}
