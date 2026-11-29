(block
  (use qumirdb)

  ;; A batch may contain only part of a run or revisit a key later. The final
  ;; aggregate combines those partial sums after repartitioning.
  (fun aggregate_sum_runs [Key Arg Sum]
       ((var input <ref TRowSet>) (var output <ref TRowSet>)
        (var key_column i64) (var arg_column i64)
        (var key_type <ptr Key>) (var arg_type <ptr Arg>) (var sum_type <ptr Sum>)) -> i64
    (block
      (var columns = (field input Columns))
      (var destinations = (field output Columns))
      (var keys = (cast (field (index columns key_column) Data) <ptr Key>))
      (var args = (cast (field (index columns arg_column) Data) <ptr Arg>))
      (var out_keys = (cast (field (index destinations 0) Data) <ptr Key>))
      (var out_sums = (cast (field (index destinations 1) Data) <ptr Sum>))
      (var selection = (field input Selection))
      (var dense = (== (cast selection i64) 0))
      (var rows = (field input RowCount))
      (var live = #f)
      (var key = (cast 0 Key))
      (var sum = (cast 0 Sum))
      (var size = 0)
      (var row = 0)
      (while (< row rows)
        (block
          (if (|| dense (!= (index selection row) (: 0 u8)))
            (block
              (var next_key = (index keys row))
              (if (|| (! live) (!= next_key key))
                (block
                  (if live
                    (block
                      (= out_keys [size] key)
                      (= out_sums [size] sum)
                      (= size (+ size 1))))
                  (= live #t)
                  (= key next_key)
                  (= sum (cast 0 Sum))))
              (= sum (+ sum (cast (index args row) Sum)))))
          (= row (+ row 1))))
      (if live
        (block
          (= out_keys [size] key)
          (= out_sums [size] sum)
          (= size (+ size 1))))
      (return size))))
