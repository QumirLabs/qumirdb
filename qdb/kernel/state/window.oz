(block
  (use qumirdb)

  ;; The window stage of the kernel ABI (#298): a TWindowNode, or the task of one
  ;; key range of the range scheme (TWindowRangeNode, wiki Window-parallelism).
  ;; Its words (KernelParams.Words): the sort key count K, each key's DESC flag,
  ;; each key's NULLS FIRST flag, the radix work slots per row, the bound of a
  ;; window that keeps its top K (-1 for none), and 1 when it reads partial
  ;; carries on input 1 after the rows of input 0.
  ;;
  ;; It keeps the batches of input 0 (qdb_kernel_keep) and their selected rows as
  ;; packed row ids (batch << 32 | row). After the end of its inputs one Run call
  ;; sorts the ids and materializes the output: the input columns, then a column
  ;; per function. The output owns its data, so the batches are given back then.

  ;; The batches the stage keeps: their descriptors contiguous, as the kernels
  ;; index them, and the kept copies to give back.
  (type WindowBatches <struct
    (Items <ptr TRowSet>)
    (Copies <ptr <ptr TRowSet>>)
    (Count i64)
    (Capacity i64)>)

  ;; The state. Run (window_run): sorts the n row ids when do_sort, folds the carries and
  ;; materializes every row into the output. Top (window_top, a bounded
  ;; window's, else null): sorts the n row ids and keeps those ranked at most k
  ;; in front; returns their count.
  (type WindowState <struct
    (Run <fnptr i64 (<ptr TRowSet> <ptr i64> <ptr i64> <ptr u32> i64
      <ptr bool> <ptr bool> bool <ptr TRowSet> i64 <ref TRowSet>)>)
    (Top <fnptr i64 (<ptr TRowSet> <ptr i64> <ptr i64> <ptr u32> i64
      <ptr bool> <ptr bool> i64)>)
    (Descs <ptr bool>)
    (NullsFirsts <ptr bool>)
    (Counts <ptr u32>)
    (WorkStride i64)
    (TopK i64)
    (ReadsCarries bool)
    (Batches WindowBatches)
    (Carries WindowBatches)
    (Rows <ptr i64>)
    (RowCount i64)
    (RowCapacity i64)
    (Work <ptr i64>)
    (WorkCapacity i64)
    ;; The leading rows the last compaction kept.
    (Kept i64)
    ;; False once a compaction kept most rows.
    (Compacting bool)
    ;; 0 reads rows (input 0), 1 reads carries (input 1), 2 outputs the rows,
    ;; 3 is done.
    (Phase i64)>)

  (fun qdb_window_create
       ((var params <ptr KernelParams>)
        (var run <fnptr i64 (<ptr TRowSet> <ptr i64> <ptr i64> <ptr u32> i64
          <ptr bool> <ptr bool> bool <ptr TRowSet> i64 <ref TRowSet>)>)
        (var top <fnptr i64 (<ptr TRowSet> <ptr i64> <ptr i64> <ptr u32> i64
          <ptr bool> <ptr bool> i64)>)) -> <ptr u8>
    (block
      (var words = (field (index params 0) Words))
      (var keys = (index words 0))
      (var flags_size = (* keys (call builtin::sizeof (cast 0 <ptr bool>))))
      (var descs = (cast (call qdb_alloc flags_size) <ptr bool>))
      (var nulls_firsts = (cast (call qdb_alloc flags_size) <ptr bool>))
      (var k = 0)
      (while (< k keys)
        (block
          (= descs [k] (!= (index words (+ k 1)) 0))
          (= nulls_firsts [k] (!= (index words (+ (+ k keys) 1)) 0))
          (= k (+ k 1))))
      (var tail = (+ (* keys 2) 1))
      (var top_k = (index words (+ tail 1)))
      (var no_batches = (: (struct ((Items (cast 0 <ptr TRowSet>)) (Copies (cast 0 <ptr <ptr TRowSet>>)) (Count 0)
                                    (Capacity 0)))
                           WindowBatches))
      (var state = (cast (call qdb_alloc (call builtin::sizeof (cast 0 <ptr WindowState>)))
                         <ptr WindowState>))
      (= state [0] (: (struct (
        (Run run)
        (Top top)
        (Descs descs)
        (NullsFirsts nulls_firsts)
        ;; The nullable radix puts the NULL rows in a 257th bucket.
        (Counts (cast (call qdb_alloc (* 257 (call builtin::sizeof (cast 0 <ptr u32>))))
                      <ptr u32>))
        (WorkStride (index words tail))
        (TopK top_k)
        (ReadsCarries (!= (index words (+ tail 2)) 0))
        (Batches no_batches)
        (Carries no_batches)
        (Rows (cast 0 <ptr i64>))
        (RowCount 0)
        (RowCapacity 0)
        (Work (cast 0 <ptr i64>))
        (WorkCapacity 0)
        (Kept 0)
        (Compacting (>= top_k 0))
        (Phase 0))) WindowState))
      (return (cast state <ptr u8>))))

  ;; Reads the rows of input 0, then the carries of input 1 when it has them;
  ;; then the call without input takes the output.
  (fun qdb_window_execute
       ((var state <ptr u8>)
        (var port i64)
        (var input <ptr TRowSet>)
        (var output <ref TRowSet>)) -> i64
    (block
      (var windows = (cast state <ptr WindowState>))
      (var phase = (field (index windows 0) Phase))
      (if (== port (call qdb_kernel_no_input))
        (block
          (if (== phase 0)
            (block (return (call qdb_kernel_need_input 0))))
          (if (== phase 1)
            (block (return (call qdb_kernel_need_input 1))))
          (if (== phase 2)
            (block (return (call window_output (index windows 0) output))))
          (return (call qdb_kernel_finished))))
      (var ended = (== (cast input i64) 0))
      (if (== port 1)
        (block
          (if ended
            (block
              (field_assign (index windows 0) Phase 2)
              (return (call qdb_kernel_has_output))))
          (if (> (field (index input 0) RowCount) 0)
            (block (call window_keep (field (index windows 0) Carries) input)))
          (return (call qdb_kernel_need_input 1))))
      (if ended
        (block
          (if (field (index windows 0) ReadsCarries)
            (block
              (field_assign (index windows 0) Phase 1)
              (return (call qdb_kernel_need_input 1))))
          (field_assign (index windows 0) Phase 2)
          (return (call qdb_kernel_has_output))))
      (call window_add (index windows 0) input)
      (return (call qdb_kernel_need_input 0))))

  ;; Keeps input and its selected rows. A bounded window compacts its rows once
  ;; those added since the last compaction reach both 16384 rows and the rows
  ;; the last one kept, so it sorts cache-sized runs.
  (fun window_add ((var window <ref WindowState>) (var lent <ptr TRowSet>))
    (block
      (var n = (field (index lent 0) RowCount))
      (if (== n 0)
        (block (return)))
      (var batch = (field (field window Batches) Count))
      (call window_keep (field window Batches) lent)
      (var copies = (field (field window Batches) Copies))
      (var copy = (index copies batch))
      (call qdb_observe_retained copy 0)
      (var input = (index copy 0))
      (call window_reserve_rows window (+ (field window RowCount) n))
      (var rows = (field window Rows))
      (var count = (field window RowCount))
      (var selection = (field input Selection))
      (var all = (== (cast selection i64) 0))
      (var base = (<< batch 32))
      (var row = 0)
      (while (< row n)
        (block
          (if (|| all (!= (index selection row) (: 0 u8)))
            (block
              (= rows [count] (| base row))
              (= count (+ count 1))
              (var kept = (field window Kept))
              (if (&& (field window Compacting)
                      (&& (>= (- count kept) 16384) (>= (- count kept) kept)))
                (block
                  (field_assign window RowCount count)
                  (call window_compact window)
                  ;; Sorting again the rows a compaction keeps pays while it drops most.
                  (field_assign window Compacting (<= (* (field window RowCount) 2) count))
                  (= count (field window RowCount))))))
          (= row (+ row 1))))
      (field_assign window RowCount count)))

  ;; Sorts the rows and keeps those ranked at most TopK.
  (fun window_compact ((var window <ref WindowState>))
    (block
      (var n = (field window RowCount))
      (call window_reserve_work window n)
      (var kept = (call (field window Top)
        (field (field window Batches) Items) (field window Rows) (field window Work)
        (field window Counts) n (field window Descs) (field window NullsFirsts)
        (field window TopK)))
      (field_assign window RowCount kept)
      (field_assign window Kept kept)))

  ;; Fills output with the window's rows and gives back the kept batches, or
  ;; finishes when it has no rows.
  (fun window_output ((var window <ref WindowState>) (var output <ref TRowSet>)) -> i64
    (block
      (var bounded = (>= (field window TopK) 0))
      ;; A bounded window's rows of the last compaction are sorted already.
      (if (&& bounded (> (field window RowCount) (field window Kept)))
        (block (call window_compact window)))
      (var n = (field window RowCount))
      (if (== n 0)
        (block
          (call window_release window)
          (field_assign window Phase 3)
          (return (call qdb_kernel_finished))))
      (call window_reserve_work window n)
      ;; oz requires a call's result to be bound; output carries this row count.
      (var materialized = (call (field window Run)
        (field (field window Batches) Items) (field window Rows) (field window Work)
        (field window Counts) n (field window Descs) (field window NullsFirsts) (! bounded)
        (field (field window Carries) Items) (field (field window Carries) Count) output))
      (call window_release window)
      (field_assign window Phase 3)
      (return (call qdb_kernel_has_output))))

  (fun window_reserve_rows ((var window <ref WindowState>) (var n i64))
    (block
      (var capacity = (field window RowCapacity))
      (if (<= n capacity)
        (block (return)))
      (var grown = (* capacity 2))
      (if (< grown n)
        (block (= grown n)))
      (var size = (call builtin::sizeof (cast 0 <ptr i64>)))
      (field_assign window Rows
        (cast (call qdb_realloc (cast (field window Rows) <ptr i8>)
                (* (field window RowCount) size) (* grown size))
              <ptr i64>))
      (field_assign window RowCapacity grown)))

  ;; The radix sort's scratch for n rows; it keeps nothing between calls.
  (fun window_reserve_work ((var window <ref WindowState>) (var n i64))
    (block
      (var slots = (* n (field window WorkStride)))
      (if (<= slots (field window WorkCapacity))
        (block (return)))
      (call qdb_free (cast (field window Work) <ptr i8>))
      (field_assign window Work
        (cast (call qdb_alloc (* slots (call builtin::sizeof (cast 0 <ptr i64>)))) <ptr i64>))
      (field_assign window WorkCapacity slots)))

  ;; Keeps the lent input past the call (qdb_kernel_keep). With
  ;; window_give_back, the only place that holds inputs across calls.
  (fun window_keep ((var batches <ref WindowBatches>) (var lent <ptr TRowSet>))
    (block
      (var count = (field batches Count))
      (if (== count (field batches Capacity))
        (block
          (var grown = (+ (* count 2) 16))
          (var size = (call builtin::sizeof (cast 0 <ptr TRowSet>)))
          (var pointer_size = (call builtin::sizeof (cast 0 <ptr <ptr TRowSet>>)))
          (field_assign batches Items
            (cast (call qdb_realloc (cast (field batches Items) <ptr i8>)
                    (* count size) (* grown size))
                  <ptr TRowSet>))
          (field_assign batches Copies
            (cast (call qdb_realloc (cast (field batches Copies) <ptr i8>)
                    (* count pointer_size) (* grown pointer_size))
                  <ptr <ptr TRowSet>>))
          (field_assign batches Capacity grown)))
      (var copy = (call qdb_kernel_keep lent))
      (var items = (field batches Items))
      (var copies = (field batches Copies))
      (= items [count] (index copy 0))
      (= copies [count] copy)
      (field_assign batches Count (+ count 1))))

  ;; The output owns its data: the rows, the work and the kept batches go now.
  (fun window_release ((var window <ref WindowState>))
    (block
      (call qdb_free (cast (field window Rows) <ptr i8>))
      (call qdb_free (cast (field window Work) <ptr i8>))
      (call window_give_back (field window Batches) #t)
      (call window_give_back (field window Carries) #f)))

  ;; Gives back the kept batches; those of the rows (input 0) leave the
  ;; instrumentation's retained input.
  (fun window_give_back ((var batches <ref WindowBatches>) (var rows bool))
    (block
      (var copies = (field batches Copies))
      (var i = 0)
      (while (< i (field batches Count))
        (block
          (if rows
            (block (call qdb_observe_released (index copies i) 0)))
          (call qdb_kernel_release (index copies i))
          (= i (+ i 1))))
      (call qdb_free (cast (field batches Items) <ptr i8>))
      (call qdb_free (cast copies <ptr i8>))
      (field_assign batches Count 0)
      (field_assign batches Capacity 0))))
