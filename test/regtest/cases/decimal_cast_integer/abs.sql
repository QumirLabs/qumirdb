-- A vector loop negates 128-bit values by a mask. With AVX-512, LLVM 22 lost the upper half of that mask.
SELECT id, abs(CAST(id AS DECIMAL(30,4))) AS v, abs(CAST(-id AS DECIMAL(30,4))) AS w FROM t;
