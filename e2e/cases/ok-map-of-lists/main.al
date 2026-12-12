// A map of lists: non-Copy values behind `get_mut`, the shape a
// front end uses to group declarations by name.
fn bucket_mut(m: &mut HashMap < String, Vec<i32>>) -> Option<&mut Vec<i32>> {
  ret m.get_mut(&String::from("a"))
}

fn bucket(m: &HashMap < String, Vec<i32>>) -> Option<&Vec<i32>> {
  ret m.get(&String::from("a"))
}

fn main() -> i32 {
  mut buckets := HashMap::<String, Vec<i32>>::new()
  _ := buckets.insert(String::from("a"), Vec::<i32>::new())
  match bucket_mut(&mut buckets) {
    Option::Some(list) => {
      list.push(1)
      list.push(2)
    }
    Option::None => {
      ret 1
    }
  }
  match bucket(&buckets) {
    Option::Some(list) => {
      if list.len() != 2 {
        ret 2
      }
    }
    Option::None => {
      ret 3
    }
  }
  if buckets.len() != 1 {
    ret 4
  }
  ret 0
}
