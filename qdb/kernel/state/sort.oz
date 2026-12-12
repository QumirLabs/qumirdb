(block
  (use qumirdb)

  ;; The sort stage, and the top-sort that keeps only the first rows. Its words
  ;; (KernelParams.Words): the rows a top-sort keeps, -1 for a full sort; the
  ;; rows of an output batch; the i64 work slots per row of the radix sort; 1
  ;; when a key is nullable (a 257th radix bucket); the key count, then each
  ;; key's descending and nulls-first flags.
  ;;
  ;; Rows are row ids, batch << 32 | row, into a store of batches. The stage
  ;; takes its input to the end, sorts it, then answers each call without input
  ;; with the next batch of sorted rows.

  ;; A full sort keeps the batches it is lent (qdb_kernel_keep) until their last
  ;; row is output; Rows counts the rows of a batch still to output.
  (type SortKept <struct (Batch <ptr TRowSet>) (Rows i64)>)

  ;; The state. Its slots: Run sorts n row ids of a store when asked, then
  ;; gathers [start, start + limit) of them into a kernel-owned output. A
  ;; top-sort's Update merges the row ids of a batch, sorted when asked, into the
  ;; kept rows and gathers the first limit of both into new kept rows; its Select
  ;; moves the first limit row ids of a batch, in order, to the front.
  (type SortState <struct
    (Run <fnptr i64 (<ptr TRowSet> <ptr i64> <ptr i64> <ptr u32> i64 <ptr bool> <ptr bool> bool
             i64 i64 <ref TRowSet>)>)
    (Update <fnptr i64 (<ptr TRowSet> <ptr TRowSet> <ptr i64> <ptr i64> <ptr u32> i64 bool
                <ptr u8> <ptr u32> i64 <ref TRowSet>)>)
    (Select <fnptr i64 (<ptr TRowSet> <ptr i64> i64 i64)>)
    (Limit i64)
    (BatchRows i64)
    (Stride i64)
    (Buckets i64)
    (Descs <ptr bool>)
    (NullsFirsts <ptr bool>)
    ;; A full sort's kept batches; a top-sort's one batch of kept rows.
    (Store <ptr TRowSet>)
    (Kept <ptr SortKept>)
    (Batches i64)
    (BatchCapacity i64)
    ;; A full sort's row ids of the rows it keeps; a top-sort's scratch. From the
    ;; end of the input, the row ids to output.
    (RowIds <ptr i64>)
    (Rows i64)
    (RowCapacity i64)
    ;; A top-sort's scratch.
    (Work <ptr i64>)
    (WorkCapacity i64)
    (Counts <ptr u32>)
    (PickSrc <ptr u8>)
    (PickIdx <ptr u32>)
    (PickCapacity i64)
    (Ended bool)
    ;; The next row id to output.
    (Cursor i64)>)

  (fun qdb_sort_create
       ((var params <ptr KernelParams>)
        (var run <fnptr i64 (<ptr TRowSet> <ptr i64> <ptr i64> <ptr u32> i64 <ptr bool> <ptr bool> bool
                       i64 i64 <ref TRowSet>)>)) -> <ptr u8>
    (block
      ;; A full sort has no Update and Select.
      (return (call qdb_top_sort_create params run
                (cast 0 <fnptr i64 (<ptr TRowSet> <ptr TRowSet> <ptr i64> <ptr i64> <ptr u32> i64 bool
                        <ptr u8> <ptr u32> i64 <ref TRowSet>)>)
                (cast 0 <fnptr i64 (<ptr TRowSet> <ptr i64> i64 i64)>)))))

  (fun qdb_top_sort_create
       ((var params <ptr KernelParams>)
        (var run <fnptr i64 (<ptr TRowSet> <ptr i64> <ptr i64> <ptr u32> i64 <ptr bool> <ptr bool> bool
                       i64 i64 <ref TRowSet>)>)
        (var update <fnptr i64 (<ptr TRowSet> <ptr TRowSet> <ptr i64> <ptr i64> <ptr u32> i64 bool
                          <ptr u8> <ptr u32> i64 <ref TRowSet>)>)
        (var select <fnptr i64 (<ptr TRowSet> <ptr i64> i64 i64)>)) -> <ptr u8>
    (block
      (var words = (field (index params 0) Words))
      (var keys = (index words 4))
      (var flag_bytes = (* keys (call builtin::sizeof (cast 0 <ptr bool>))))
      (var descs = (cast (call qdb_alloc flag_bytes) <ptr bool>))
      (var nulls_firsts = (cast (call qdb_alloc flag_bytes) <ptr bool>))
      (var k = 0)
      (while (< k keys)
        (block
          (= descs [k] (!= (index words (+ 5 k)) 0))
          (= nulls_firsts [k] (!= (index words (+ (+ 5 keys) k)) 0))
          (= k (+ k 1))))
      (var limit = (index words 0))
      (var buckets = (+ 256 (index words 3)))
      (var store = (cast 0 <ptr TRowSet>))
      (var batches = 0)
      (var counts = (cast 0 <ptr u32>))
      (if (>= limit 0)
        (block
          (= store (cast (call qdb_alloc (call builtin::sizeof store)) <ptr TRowSet>))
          (= store [0] (: (struct ((Columns (cast 0 <ptr TColumn>)) (ColumnCount 0) (RowCount 0)
                                   (Selection (cast 0 <ptr u8>)) (Hash (cast 0 <ptr u64>))
                                   (Destroy (cast 0 <ptr i64>)) (Private (cast 0 <ptr i64>))
                                   (RefCount 0))) TRowSet))
          (= batches 1)
          (= counts (cast (call qdb_alloc (* buckets (call builtin::sizeof counts))) <ptr u32>))))
      (var state = (cast (call qdb_alloc (call builtin::sizeof (cast 0 <ptr SortState>)))
                         <ptr SortState>))
      (= state [0] (: (struct ((Run run) (Update update) (Select select)
                               (Limit limit) (BatchRows (index words 1)) (Stride (index words 2))
                               (Buckets buckets) (Descs descs) (NullsFirsts nulls_firsts)
                               (Store store) (Kept (cast 0 <ptr SortKept>))
                               (Batches batches) (BatchCapacity batches)
                               (RowIds (cast 0 <ptr i64>)) (Rows 0) (RowCapacity 0)
                               (Work (cast 0 <ptr i64>)) (WorkCapacity 0) (Counts counts)
                               (PickSrc (cast 0 <ptr u8>)) (PickIdx (cast 0 <ptr u32>))
                               (PickCapacity 0) (Ended #f) (Cursor 0))) SortState))
      (return (cast state <ptr u8>))))

  ;; Takes each batch of input 0; at its end sorts, then outputs the sorted rows
  ;; a batch per call and finishes with the last one.
  (fun qdb_sort_execute
       ((var state <ptr u8>)
        (var port i64)
        (var input <ptr TRowSet>)
        (var output <ref TRowSet>)) -> i64
    (block
      (var states = (cast state <ptr SortState>))
      ;; The call without input asks for the next output: there is none before
      ;; the end of the input.
      (if (== port (call qdb_kernel_no_input))
        (block
          (if (field (index states 0) Ended)
            (block (return (call qdb_sort_emit (index states 0) output))))
          (return (call qdb_kernel_need_input 0))))
      ;; A null input ends its port.
      (if (== (cast input i64) 0)
        (block
          (call qdb_sort_finish (index states 0))
          (return (call qdb_sort_emit (index states 0) output))))
      (if (< (field (index states 0) Limit) 0)
        (block (call qdb_sort_add (index states 0) input))
        (block (call qdb_top_sort_add (index states 0) input)))
      (return (call qdb_kernel_need_input 0))))

  ;; A full sort keeps each batch that selects rows, zero-copy, and appends the
  ;; row ids of those rows.
  (fun qdb_sort_add ((var s <ref SortState>) (var input <ptr TRowSet>))
    (block
      (var batch = (field s Batches))
      (var n = (call qdb_sort_selected s input (field s Rows) (<< batch 32) 0))
      (if (== n 0)
        (block (return)))
      (if (== batch (field s BatchCapacity))
        (block
          (var capacity = (+ (* batch 2) 16))
          (var size = (call builtin::sizeof (cast 0 <ptr TRowSet>)))
          (field_assign s Store (cast (call qdb_realloc (cast (field s Store) <ptr i8>)
                                        (* batch size) (* capacity size)) <ptr TRowSet>))
          (var kept_size = (call builtin::sizeof (cast 0 <ptr SortKept>)))
          (field_assign s Kept (cast (call qdb_realloc (cast (field s Kept) <ptr i8>)
                                       (* batch kept_size) (* capacity kept_size)) <ptr SortKept>))
          (field_assign s BatchCapacity capacity)))
      (var kept = (call qdb_kernel_keep input))
      (call qdb_observe_retained kept 0)
      (var store = (field s Store))
      (= store [batch] (index kept 0))
      (var holds = (field s Kept))
      (= holds [batch] (: (struct ((Batch kept) (Rows n))) SortKept))
      (field_assign s Batches (+ batch 1))
      ;; The radix counts and the row ids of a batch are 32-bit.
      (if (> (+ (field s Rows) n) 4294967295)
        (block (call qdb_kernel_fail "sort: more than 4294967295 rows")))
      (field_assign s Rows (+ (field s Rows) n))))

  ;; A top-sort merges each batch into the rows it keeps: through a heap when
  ;; the batch is much larger than the limit, else through a radix sort.
  (fun qdb_top_sort_add ((var s <ref SortState>) (var input <ptr TRowSet>))
    (block
      (var limit = (field s Limit))
      (if (<= limit 0)
        (block (return)))
      ;; The update leaves at most limit of the kept and the selected rows.
      (var store = (field s Store))
      (var room = (+ (field (index store 0) RowCount) (field (index input 0) RowCount)))
      (if (> room limit)
        (block (= room limit)))
      (var n = (call qdb_sort_selected s input 0 0 room))
      (if (== n 0)
        (block (return)))
      (var ids = (field s RowIds))
      (var sort_input = #t)
      ;; The heap repairs at most ten levels (limit <= 1024) and drops at least
      ;; three quarters of the batch; a larger limit is safer with the radix sort.
      (if (&& (<= limit 1024) (<= limit (// n 4)))
        (block
          (= n (call (field s Select) input ids n limit))
          (= sort_input #f)))
      (if sort_input
        (block
          (var work = (* n (field s Stride)))
          (if (> work (field s WorkCapacity))
            (block
              (call qdb_free (cast (field s Work) <ptr i8>))
              (field_assign s Work (cast (call qdb_alloc (* work (call builtin::sizeof ids))) <ptr i64>))
              (field_assign s WorkCapacity work)))))
      (var picks = (+ (field (index store 0) RowCount) n))
      (if (> picks limit)
        (block (= picks limit)))
      (if (> picks (field s PickCapacity))
        (block
          (call qdb_free (cast (field s PickSrc) <ptr i8>))
          (call qdb_free (cast (field s PickIdx) <ptr i8>))
          (field_assign s PickSrc (cast (call qdb_alloc picks) <ptr u8>))
          (field_assign s PickIdx
            (cast (call qdb_alloc (* picks (call builtin::sizeof (cast 0 <ptr u32>)))) <ptr u32>))
          (field_assign s PickCapacity picks)))
      (var kept = (: (struct ((Columns (cast 0 <ptr TColumn>)) (ColumnCount 0) (RowCount 0)
                              (Selection (cast 0 <ptr u8>)) (Hash (cast 0 <ptr u64>))
                              (Destroy (cast 0 <ptr i64>)) (Private (cast 0 <ptr i64>))
                              (RefCount 0))) TRowSet))
      (if (> (call (field s Update) store input ids (field s Work) (field s Counts) n sort_input
                   (field s PickSrc) (field s PickIdx) limit kept) 0)
        (block
          (if (> (field (index store 0) RowCount) 0)
            (block (call qdb_observe_released store 0)))
          (call qdb_rowset_free (index store 0))
          (= store [0] kept)
          (call qdb_observe_retained store 0)))))

  ;; Writes the row ids, tag | row, of the rows a batch selects from row id `at`
  ;; on, with room for at least `room` there; returns their count.
  (fun qdb_sort_selected
       ((var s <ref SortState>) (var input <ptr TRowSet>) (var at i64) (var tag i64) (var room i64)) -> i64
    (block
      (var rows = (field (index input 0) RowCount))
      (if (< room rows)
        (block (= room rows)))
      (if (> (+ at room) (field s RowCapacity))
        (block
          (var capacity = (* (field s RowCapacity) 2))
          (if (< capacity (+ at room))
            (block (= capacity (+ at room))))
          (var id_size = (call builtin::sizeof (cast 0 <ptr i64>)))
          (field_assign s RowIds (cast (call qdb_realloc (cast (field s RowIds) <ptr i8>)
                                         (* at id_size) (* capacity id_size)) <ptr i64>))
          (field_assign s RowCapacity capacity)))
      (var ids = (field s RowIds))
      (var selection = (field (index input 0) Selection))
      (var n = 0)
      (var row = 0)
      (while (< row rows)
        (block
          (if (|| (== (cast selection i64) 0) (!= (index selection row) (: 0 u8)))
            (block
              (= ids [(+ at n)] (| tag row))
              (= n (+ n 1))))
          (= row (+ row 1))))
      (return n)))

  ;; At the end of the input a full sort sorts the row ids of its rows; a
  ;; top-sort's kept rows are in order already.
  (fun qdb_sort_finish ((var s <ref SortState>))
    (block
      (field_assign s Ended #t)
      (if (>= (field s Limit) 0)
        (block
          (field_assign s Rows (call qdb_sort_selected s (field s Store) 0 0 0))
          (return)))
      (var total = (field s Rows))
      (if (== total 0)
        (block (return)))
      (var work = (cast (call qdb_alloc (* (* total (field s Stride)) (call builtin::sizeof (cast 0 <ptr i64>))))
                        <ptr i64>))
      (var counts = (cast (call qdb_alloc (* (field s Buckets) (call builtin::sizeof (cast 0 <ptr u32>))))
                          <ptr u32>))
      (var unused = (: (struct ((Columns (cast 0 <ptr TColumn>)) (ColumnCount 0) (RowCount 0)
                                (Selection (cast 0 <ptr u8>)) (Hash (cast 0 <ptr u64>))
                                (Destroy (cast 0 <ptr i64>)) (Private (cast 0 <ptr i64>))
                                (RefCount 0))) TRowSet))
      (var sorted = (call (field s Run) (field s Store) (field s RowIds) work counts total
                      (field s Descs) (field s NullsFirsts) #t 0 0 unused))
      (call qdb_free (cast work <ptr i8>))
      (call qdb_free (cast counts <ptr i8>))))

  ;; Fills output with the next batch of sorted rows; the last one finishes.
  (fun qdb_sort_emit ((var s <ref SortState>) (var output <ref TRowSet>)) -> i64
    (block
      (var total = (field s Rows))
      (var cursor = (field s Cursor))
      (var n = (- total cursor))
      (if (> n (field s BatchRows))
        (block (= n (field s BatchRows))))
      (if (> n 0)
        (block
          (var start = cursor)
          (= cursor (+ cursor (call (field s Run) (field s Store) (field s RowIds) (cast 0 <ptr i64>)
                                (cast 0 <ptr u32>) total (cast 0 <ptr bool>) (cast 0 <ptr bool>)
                                #f cursor n output)))
          (field_assign s Cursor cursor)
          (if (< (field s Limit) 0)
            (block (call qdb_sort_give_back s start cursor)))))
      (if (< cursor total)
        (block (return (call qdb_kernel_has_output))))
      (call qdb_sort_release s)
      (return (call qdb_kernel_finished))))

  ;; The outputs are copies, so a full sort gives a kept batch back as soon as
  ;; its last row is output.
  (fun qdb_sort_give_back ((var s <ref SortState>) (var from i64) (var to i64))
    (block
      (var ids = (field s RowIds))
      (var holds = (field s Kept))
      (var i = from)
      (while (< i to)
        (block
          (var b = (>> (index ids i) 32))
          (var hold = (index holds b))
          (var left = (- (field hold Rows) 1))
          (= holds [b] (: (struct ((Batch (field hold Batch)) (Rows left))) SortKept))
          (if (== left 0)
            (block
              (call qdb_observe_released (field hold Batch) 0)
              (call qdb_kernel_release (field hold Batch))))
          (= i (+ i 1))))))

  ;; After the last output: a top-sort's kept rows and the scratch go back to the
  ;; heap; a full sort gave its batches back already.
  (fun qdb_sort_release ((var s <ref SortState>))
    (block
      (var store = (field s Store))
      (if (>= (field s Limit) 0)
        (block
          (if (> (field (index store 0) RowCount) 0)
            (block (call qdb_observe_released store 0)))
          (call qdb_rowset_free (index store 0))))
      (call qdb_free (cast store <ptr i8>))
      (call qdb_free (cast (field s Kept) <ptr i8>))
      (call qdb_free (cast (field s RowIds) <ptr i8>))
      (call qdb_free (cast (field s Work) <ptr i8>))
      (call qdb_free (cast (field s Counts) <ptr i8>))
      (call qdb_free (cast (field s PickSrc) <ptr i8>))
      (call qdb_free (cast (field s PickIdx) <ptr i8>))
      (call qdb_free (cast (field s Descs) <ptr i8>))
      (call qdb_free (cast (field s NullsFirsts) <ptr i8>)))))
