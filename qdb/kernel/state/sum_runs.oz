(block
  (use qumirdb)

  ;; The sum-runs stage: a grouped SUM over runs of equal adjacent keys, the
  ;; partial phase before the exchange. Its words (KernelParams.Words): the
  ;; width of the key, then of the sum.
  ;;
  ;; Each batch of input 0 gives one output batch: a (key, sum) row per run.
  ;; Its owner record holds the columns and their two buffers.

  ;; The state: the query's entry point, which writes the runs of a batch and
  ;; returns their count, and the widths of the words.
  (type SumRunsState <struct
    (Entry <fnptr i64 (<ref TRowSet> <ref TRowSet>)>)
    (KeyWidth i64)
    (SumWidth i64)>)

  (fun qdb_sum_runs_create
       ((var params <ptr KernelParams>)
        (var entry <fnptr i64 (<ref TRowSet> <ref TRowSet>)>)) -> <ptr u8>
    (block
      (var words = (field (index params 0) Words))
      (var state = (cast (call qdb_alloc (call builtin::sizeof (cast 0 <ptr SumRunsState>)))
                         <ptr SumRunsState>))
      (= state [0] (: (struct ((Entry entry) (KeyWidth (index words 0)) (SumWidth (index words 1))))
                      SumRunsState))
      (return (cast state <ptr u8>))))

  ;; Sets column to data, without a mask.
  (fun qdb_sum_runs_column ((var column <ref TColumn>) (var data <ptr i8>))
    (block
      (field_assign column Data data)
      (field_assign column DataBitOffset (: 0 i32))
      (field_assign column Mask (cast 0 <ptr u8>))
      (field_assign column MaskBitOffset (: 0 i32))
      (field_assign column Offsets (cast 0 <ptr i64>))
      (field_assign column OffsetWidth (: 0 u8))
      (field_assign column Dictionary (cast 0 <ptr StringDictionary>))))

  ;; Fills output with the runs of each batch of input 0 and finishes at the end
  ;; of the input.
  (fun qdb_sum_runs_execute
       ((var state <ptr u8>)
        (var port i64)
        (var input <ptr TRowSet>)
        (var output <ref TRowSet>)) -> i64
    (block
      ;; The call without input asks for the next output: the stage keeps none.
      (if (== port (call qdb_kernel_no_input))
        (block (return (call qdb_kernel_need_input 0))))
      (if (== (cast input i64) 0)
        (block (return (call qdb_kernel_finished))))
      (var n = (field (index input 0) RowCount))
      (if (== n 0)
        (block (return (call qdb_kernel_need_input 0))))
      (var states = (cast state <ptr SumRunsState>))
      (var sum_runs = (index states 0))
      ;; At most a run per row: the columns, then the keys and the sums.
      (var columns = (call qdb_rowset_begin output 2 0 2 0))
      (var keys = (call qdb_alloc (* n (field sum_runs KeyWidth))))
      (var sums = (call qdb_alloc (* n (field sum_runs SumWidth))))
      (call qdb_rowset_own output 1 keys)
      (call qdb_rowset_own output 2 sums)
      (call qdb_sum_runs_column (index columns 0) keys)
      (call qdb_sum_runs_column (index columns 1) sums)
      (field_assign output RowCount (call (field sum_runs Entry) (index input 0) output))
      (return (call qdb_kernel_need_input 0)))))
