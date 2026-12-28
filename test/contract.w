fn main() u8
{
	return sub(3, 1);
}

fn sub(a: u8, b: u8) u8
	#pre(a > b)
	#pre(b != 0)
	#post(#return < a)
{
	return a - b;
}
