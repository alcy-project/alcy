// The rules. Nothing here draws, and nothing here asks who is playing:
// a square is owned or it is not, and three in a line ends the game.

pub enum Cell {
  X,
  O,
  Empty,
}

pub struct Board {
  cells: [Cell; 9],
}

// Two marks are the same mark. `Cell` carries no `Eq` of its own - the
// equality specs are the project's - so the board asks what each square
// holds instead of comparing.
fn same(a: Cell, b: Cell) -> bool {
  ret match a {
    Cell::Empty => match b {
      Cell::Empty => true,
      _ => false,
    },
    Cell::X => match b {
      Cell::X => true,
      _ => false,
    },
    Cell::O => match b {
      Cell::O => true,
      _ => false,
    },
  }
}

fn empty(cell: Cell) -> bool {
  ret match cell {
    Cell::Empty => true,
    _ => false,
  }
}

pub impl Board {
  pub fn new() -> Board {
    ret Board { cells: [Cell::Empty; 9] }
  }

  pub fn place(mut self: &mut Self, square: usize, mark: Cell) {
    self.cells[square] = mark
  }

  pub fn at(self: &Self, square: usize) -> Cell {
    ret self.cells[square]
  }

  pub fn full(self: &Self) -> bool {
    for cell in self.cells.iter() {
      if empty(*cell) {
        ret false
      }
    }
    ret true
  }

  // The mark that owns the line through `a`, `b`, and `c`, or Empty
  // when the line is split or unclaimed.
  fn line(self: &Self, a: usize, b: usize, c: usize) -> Cell {
    mark := self.cells[a]
    if empty(mark) {
      ret Cell::Empty
    }
    if same(mark, self.cells[b]) && same(mark, self.cells[c]) {
      ret mark
    }
    ret Cell::Empty
  }

  pub fn winner(self: &Self) -> Cell {
    for row in 0..<3usize {
      won := self.line(row * 3usize, row * 3usize + 1usize, row * 3usize + 2usize)
      if !empty(won) {
        ret won
      }
    }
    for column in 0..<3usize {
      won := self.line(column, column + 3usize, column + 6usize)
      if !empty(won) {
        ret won
      }
    }
    won := self.line(0usize, 4usize, 8usize)
    if !empty(won) {
      ret won
    }
    ret self.line(2usize, 4usize, 6usize)
  }
}
