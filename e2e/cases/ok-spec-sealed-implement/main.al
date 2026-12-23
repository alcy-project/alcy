struct Grid {
  cell: i32,
}

impl Index < usize, i32 > for Grid {
  fn index(self: &Self, _i: usize) -> &i32 {
    ret &self.cell
  }
}

fn main() -> i32 {
  ret 0
}
