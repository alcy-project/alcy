// The drawing. This file knows what a square looks like and nothing
// about who won: change it and the rules never notice.

use package::board::Board
use package::board::Cell

fn draw_cell(cell: Cell) {
  match cell {
    Cell::X => print("X"),
    Cell::O => print("O"),
    Cell::Empty => print("."),
  }
}

pub fn draw(board: &Board) {
  for row in 0..<3usize {
    for column in 0..<3usize {
      if column != 0 {
        print(" ")
      }
      draw_cell(board.at(row * 3usize + column))
    }
    println("")
  }
}
