// The ASTC output is measured with the runtime's own decoder (runtime/nvn/astc.c), so compile it in.
fn main() {
    let src = "../../../runtime/nvn/astc.c";
    println!("cargo:rerun-if-changed={src}");
    cc::Build::new().file(src).std("c11").opt_level(2).compile("sky_astc");
}
