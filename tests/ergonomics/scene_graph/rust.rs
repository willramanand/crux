// Reference twin (not built in CI). Rust std has no generational store either; games use a
// crate (slotmap, generational-arena) or hand-write this. Hand-written here to match crux.cx.
#[derive(Clone, Copy, PartialEq)]
struct NodeHandle { index: u32, generation: u32 }

#[derive(Clone, Copy)]
struct Node { parent: Option<NodeHandle>, local_x: f32, world_x: f32 }

struct NodeStore { nodes: Vec<Node>, generations: Vec<u32>, used: Vec<bool> }

impl NodeStore {
    fn insert(&mut self, node: Node) -> NodeHandle {
        if let Some(i) = self.used.iter().position(|u| !u) {
            self.used[i] = true;
            self.nodes[i] = node;
            return NodeHandle { index: i as u32, generation: self.generations[i] };
        }
        self.nodes.push(node);
        self.generations.push(0);
        self.used.push(true);
        NodeHandle { index: (self.nodes.len() - 1) as u32, generation: 0 }
    }
    fn valid(&self, h: NodeHandle) -> bool {
        let i = h.index as usize;
        i < self.nodes.len() && self.used[i] && self.generations[i] == h.generation
    }
    fn remove(&mut self, h: NodeHandle) {
        if self.valid(h) {
            self.used[h.index as usize] = false;
            self.generations[h.index as usize] += 1;
        }
    }
    fn update(&mut self) {
        for i in 0..self.nodes.len() {
            if !self.used[i] { continue; }
            let base = match self.nodes[i].parent {
                Some(p) if self.valid(p) => self.nodes[p.index as usize].world_x,
                _ => 0.0,
            };
            self.nodes[i].world_x = base + self.nodes[i].local_x;
        }
    }
}

fn main() {
    let mut store = NodeStore { nodes: Vec::new(), generations: Vec::new(), used: Vec::new() };
    let root = store.insert(Node { parent: None, local_x: 1.0, world_x: 0.0 });
    let child = store.insert(Node { parent: Some(root), local_x: 2.0, world_x: 0.0 });
    store.update();
    if store.nodes[child.index as usize].world_x != 3.0 { std::process::exit(1); }
    store.remove(child);
    std::process::exit(if store.valid(child) { 2 } else { 0 });
}
