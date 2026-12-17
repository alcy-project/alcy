// The game. The moves are the script; the rules say when it ends and
// the drawing says what the player sees.

use board::Board
use board::Cell
use render::draw

fn main() -> i32 {
  mut board := Board::new()
  moves := [4usize, 0usize, 2usize, 8usize, 6usize]
  for turn in 0..<moves.len() {
    square := moves[turn]
    mark := if turn % 2 == 0 {
      Cell::X
    } else {
      Cell::O
    }
    board.place(square, mark)
    println("after move {}:", turn + 1)
    draw(&board)
  }
  match board.winner() {
    Cell::X => println("X wins"),
    Cell::O => println("O wins"),
    Cell::Empty => println("draw"),
  }
  ret 0
}
