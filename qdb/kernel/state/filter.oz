(block
  ;; The filter stage of the kernel ABI (#298). Its words (KernelStatic.Words):
  ;; the number of kept input columns, -1 to keep all of them, then their
  ;; indices.
  ;;
  ;; An output is a view over its input: the input's columns, possibly narrowed,
  ;; and a selection of its own. Its owner record (TRowSet.Private) holds the
  ;; count of buffers to free, the buffers, the count of taken inputs and the
  ;; inputs; the host's DestroyKernelOwnedRowSet frees and releases them.

  ;; Fills output with a view over input and returns the selection the predicate
  ;; fills; null, with output.RowCount = 0, for an empty batch.
  (fun qdb_filter_view
       ((var header <ref KernelStatic>)
        (var input <ref TRowSet>)
        (var output <ref TRowSet>)) -> <ptr u8>
    ;; Inline: an automatic import would spend the cached JIT's inlining budget
    ;; (4096 instructions per query, qumir CollectInlineDefinitions) that later
    ;; row-join and aggregate kernels need: q39 +7%, q78 +4% at TPC-DS SF10.
    (attrs inline)
    (block
      (var words = (field header Words))
      (var n = (field input RowCount))
      (field_assign output RowCount 0)
      (if (== n 0)
        (block (return (cast 0 <ptr u8>))))
      (var kept = (index words 0))
      (var buffers = 1)
      (if (>= kept 0)
        (block (= buffers 2)))
      ;; The buffers, then the count of taken inputs and the slot of this one.
      (var owners = (cast (call qdb_alloc (* (+ buffers 3) 8)) <ptr i64>))
      (var selection = (cast (call qdb_alloc n) <ptr u8>))
      (= owners [0] buffers)
      (= owners [1] (cast selection i64))
      (= owners [(+ buffers 1)] 0)
      (var columns = (field input Columns))
      (var column_count = (field input ColumnCount))
      (if (>= kept 0)
        (block
          ;; 56 is sizeof(TColumn): oz has no sizeof, the static_assert in qdb/io/io.h guards it.
          (var narrowed = (cast (call qdb_alloc (* (+ kept 1) 56)) <ptr TColumn>))
          (var i = 0)
          (while (< i kept)
            (block
              (= narrowed [i] (index columns (index words (+ i 1))))
              (= i (+ i 1))))
          (= owners [2] (cast narrowed i64))
          (= columns narrowed)
          (= column_count kept)))
      (field_assign output Columns columns)
      (field_assign output ColumnCount column_count)
      (field_assign output RowCount n)
      (field_assign output Selection selection)
      (field_assign output Hash (field input Hash))
      (field_assign output Destroy (cast 0 <ptr i64>))
      (field_assign output Private owners)
      (field_assign output RefCount 1)
      (return selection)))

  ;; Moves input into the owner record of output, its view, once the predicate
  ;; has run: the host's release of input becomes a no-op.
  (fun qdb_filter_take ((var input <ref TRowSet>) (var output <ref TRowSet>))
    ;; Inline for the budget, as qdb_filter_view.
    (attrs inline)
    (block
      ;; 64 is sizeof(TRowSet), as above.
      (var taken = (cast (call qdb_alloc 64) <ptr TRowSet>))
      (= taken [0] input)
      (field_assign input Destroy (cast 0 <ptr i64>))
      (var owners = (field output Private))
      (var buffers = (index owners 0))
      (= owners [(+ buffers 1)] 1)
      (= owners [(+ buffers 2)] (cast taken i64)))))
