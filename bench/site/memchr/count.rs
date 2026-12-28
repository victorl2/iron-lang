// Same literal and output as count.iron, using the memmem byte searcher.
fn main() {
    let mut args = std::env::args().skip(1);
    let needle = args.next().expect("missing search term");
    let data = std::fs::read(args.next().expect("missing log path")).expect("cannot read log");
    println!("{}", memchr::memmem::find_iter(&data, needle.as_bytes()).count());
}
