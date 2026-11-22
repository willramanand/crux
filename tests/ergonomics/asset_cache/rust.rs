// Reference twin (not built in CI). The natural shape (`if let Some(t) = self.find(id) { return t; }`
// then insert) is E0499 under today's NLL ("problem case 3", accepted only by Polonius); stable
// Rust needs a second lookup by index. Crux accepts the natural shape (crux.cx).
#[derive(Clone, Copy)]
struct Texture { id: u32, width: u32 }

struct Cache { textures: Vec<Texture> }

impl Cache {
    fn get_or_load(&mut self, id: u32) -> &mut Texture {
        if let Some(i) = self.textures.iter().position(|t| t.id == id) {
            return &mut self.textures[i];
        }
        self.textures.push(Texture { id, width: id * 16 });
        self.textures.last_mut().unwrap()
    }
}

fn main() {
    let mut cache = Cache { textures: Vec::new() };
    cache.get_or_load(3).width += 1;
    cache.get_or_load(5);
    let ok = cache.get_or_load(3).width == 49 && cache.textures.len() == 2;
    std::process::exit(if ok { 0 } else { 1 });
}
