# letancy-real
This test is new version of letancy project written in Java

After some conversations with Claude it provided me with test
which does prevent processor to use out-of-order execution of
memory read in loop. Trick is to read cell index which is get
from cell with previous index. In loop

p=array[p]

The results are in Polish, but it looks that the worst case
scenario when we read one value from random memory cell
we have 10 million reads per second only. 
(second summary - first row)

You can ask your A.I. but it looks that the slowest part
is opening row in DDR RAM . That is not so bad if we read 
more data from given row, but very bad in case of single
read which was not in processor cache.
