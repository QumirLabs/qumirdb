(block
  (use qumirdb)

  ;; The grouping-sets stage: a table per set (kernel/state/aggregate.oz runs
  ;; one). A set aggregated from its smallest superset folds that superset's
  ;; groups with the merge program; the others fold the input rows. A table sees
  ;; its rows as the set's view: a leading i32 column with the set's id, then the
  ;; key columns it does not group by turned NULL.
  ;;
  ;; Its words (KernelParams.Words, GroupingSetsStageWords): the count of sets,
  ;; the count of key columns, the plans of the tables of the input and of the
  ;; merge program (5 words each, as AggregateStageWords), then per set,
  ;; supersets first: its id, the id of its superset (-1 for the input) and a
  ;; word per key column, 1 if the set groups by it; then the count and the
  ;; indices of the string metadata buffers of the input program, and of the
  ;; merge program.
  ;;
  ;; At the end of the input it emits a set per call, supersets first, and
  ;; finishes with the last one. The table of an empty set holds its one group
  ;; from the start.

  ;; The tables of one program, decoded from the words.
  (type GroupingSetsPlan <struct
    (Rows bool)
    (Slots i64)
    (InitialGroups i64)
    (RowSwitchGroups i64)
    (RowExpectedGroups i64)
    (StringBufferCount i64)
    (StringBuffers <ptr i64>)>)

  (type GroupingSet <struct
    (Id i64)
    ;; The id of the set whose groups it folds, or -1 for the input rows.
    (Parent i64)
    ;; The program of its table: 0 the input's, 1 the merge.
    (Program i64)
    ;; 1 for each key column it groups by, else 0.
    (Grouped <ptr i64>)
    ;; Groups by no key column.
    (Empty bool)>)

  (type GroupingSetsState <struct
    (Dispatch <fnptr i64 (<ref HashTable> <ref TRowSet> i64 i64)>)
    (Finalize <fnptr i64 (<ref HashTable> <ref TRowSet>)>)
    (MergeDispatch <fnptr i64 (<ref HashTable> <ref TRowSet> i64 i64)>)
    (MergeFinalize <fnptr i64 (<ref HashTable> <ref TRowSet>)>)
    ;; By program.
    (Plans <ptr GroupingSetsPlan>)
    ;; In emission order.
    (Sets <ptr GroupingSet>)
    (Count i64)
    (Keys i64)
    ;; By set id.
    (Tables <ptr HashTable>)
    ;; 0 before the tables are initialized, 1 while they fold the input, 2 while
    ;; the sets go out.
    (Phase i64)
    ;; The sets that went out.
    (Emitted i64)>)

  ;; Decodes the plan of program p at word `at` and its string metadata buffers
  ;; at word `buffers`.
  (fun qdb_grouping_sets_decode_plan
       ((var plans <ptr GroupingSetsPlan>) (var p i64) (var words <ptr i64>) (var at i64)
        (var buffers i64))
    (block
      (var word_size = (call builtin::sizeof (cast 0 <ptr i64>)))
      (= plans [p] (: (struct ((Rows (== (index words at) 1))
                               (Slots (index words (+ at 1)))
                               (InitialGroups (index words (+ at 2)))
                               (RowSwitchGroups (index words (+ at 3)))
                               (RowExpectedGroups (index words (+ at 4)))
                               (StringBufferCount (index words buffers))
                               (StringBuffers
                                 (cast (+ (cast words i64) (* (+ buffers 1) word_size))
                                       <ptr i64>))))
                      GroupingSetsPlan))))

  (fun qdb_grouping_sets_create
       ((var params <ptr KernelParams>)
        (var dispatch <fnptr i64 (<ref HashTable> <ref TRowSet> i64 i64)>)
        (var finalize <fnptr i64 (<ref HashTable> <ref TRowSet>)>)
        (var merge_dispatch <fnptr i64 (<ref HashTable> <ref TRowSet> i64 i64)>)
        (var merge_finalize <fnptr i64 (<ref HashTable> <ref TRowSet>)>)) -> <ptr u8>
    (block
      (var word_size = (call builtin::sizeof (cast 0 <ptr i64>)))
      (var words = (field (index params 0) Words))
      (var count = (index words 0))
      (var keys = (index words 1))
      (var plans =
        (cast (call qdb_alloc (* 2 (call builtin::sizeof (cast 0 <ptr GroupingSetsPlan>))))
              <ptr GroupingSetsPlan>))
      (var buffers = (+ 12 (* count (+ 2 keys))))
      (call qdb_grouping_sets_decode_plan plans 0 words 2 buffers)
      (call qdb_grouping_sets_decode_plan plans 1 words 7 (+ (+ buffers 1) (index words buffers)))
      (var sets =
        (cast (call qdb_alloc (* count (call builtin::sizeof (cast 0 <ptr GroupingSet>))))
              <ptr GroupingSet>))
      (var grouped = (cast (call qdb_alloc (* (* count keys) word_size)) <ptr i64>))
      (var i = 0)
      (while (< i count)
        (block
          (var at = (+ 12 (* i (+ 2 keys))))
          (var flags = (cast (+ (cast grouped i64) (* (* i keys) word_size)) <ptr i64>))
          (var empty = #t)
          (var k = 0)
          (while (< k keys)
            (block
              (= flags [k] (index words (+ (+ at 2) k)))
              (if (!= (index flags k) 0)
                (block (= empty #f)))
              (= k (+ k 1))))
          (var program = 0)
          (if (>= (index words (+ at 1)) 0)
            (block (= program 1)))
          (= sets [i] (: (struct ((Id (index words at)) (Parent (index words (+ at 1)))
                                  (Program program) (Grouped flags) (Empty empty)))
                         GroupingSet))
          (= i (+ i 1))))
      ;; The table operations expect zeroed tables.
      (var table_words =
        (* count (/ (call builtin::sizeof (cast 0 <ptr HashTable>)) word_size)))
      (var tables = (cast (call qdb_alloc (* table_words word_size)) <ptr i64>))
      (= i 0)
      (while (< i table_words)
        (block
          (= tables [i] 0)
          (= i (+ i 1))))
      (var state =
        (cast (call qdb_alloc (call builtin::sizeof (cast 0 <ptr GroupingSetsState>)))
              <ptr GroupingSetsState>))
      (= state [0] (: (struct ((Dispatch dispatch) (Finalize finalize)
                               (MergeDispatch merge_dispatch) (MergeFinalize merge_finalize)
                               (Plans plans) (Sets sets) (Count count) (Keys keys)
                               (Tables (cast tables <ptr HashTable>)) (Phase 0) (Emitted 0)))
                      GroupingSetsState))
      (return (cast state <ptr u8>))))

  ;; A table operation of program p.
  (fun qdb_grouping_sets_dispatch
       ((var sets GroupingSetsState) (var p i64) (var table <ref HashTable>)
        (var batch <ref TRowSet>) (var arg i64) (var op i64)) -> i64
    (block
      (if (== p 1)
        (block (return (call (field sets MergeDispatch) table batch arg op))))
      (return (call (field sets Dispatch) table batch arg op))))

  ;; Reports the table of `set` to the task's instrumentation, with the string
  ;; metadata buffers of its program.
  (fun qdb_grouping_sets_observe ((var sets GroupingSetsState) (var set GroupingSet))
    (block
      (var plans = (field sets Plans))
      (var plan = (index plans (field set Program)))
      (var table = (cast (+ (cast (field sets Tables) i64)
                            (* (field set Id) (call builtin::sizeof (cast 0 <ptr HashTable>))))
                         <ptr HashTable>))
      (call qdb_observe_hash
        table (field set Id) 0 (field plan StringBuffers) (field plan StringBufferCount))))

  ;; Initializes the table of `set` as its plan says; an empty set seeds its
  ;; group into the smallest swiss table, of 8 slots. `batch` is any rowset:
  ;; these operations do not read it. False when the table cannot be
  ;; initialized.
  (fun qdb_grouping_sets_init
       ((var sets GroupingSetsState) (var set GroupingSet) (var batch <ref TRowSet>)) -> bool
    (block
      (var p = (field set Program))
      (var plans = (field sets Plans))
      (var plan = (index plans p))
      (var tables = (field sets Tables))
      (var id = (field set Id))
      (var done = 0)
      (if (field set Empty)
        (block
          (= done (call qdb_grouping_sets_dispatch sets p (index tables id) batch 8 6))
          (if (!= done 0)
            (block
              (= done (call qdb_grouping_sets_dispatch sets p (index tables id) batch id 7))))
          (return (!= done 0))))
      (if (field plan Rows)
        (block
          (= done (call qdb_grouping_sets_dispatch
                    sets p (index tables id) batch (field plan InitialGroups) 3)))
        (block
          (= done (call qdb_grouping_sets_dispatch
                    sets p (index tables id) batch (field plan Slots) 6))))
      (if (== done 0)
        (block (return #f)))
      ;; These only set a field of the table.
      (if (!= (field plan RowSwitchGroups) 0)
        (block
          (= done (call qdb_grouping_sets_dispatch
                    sets p (index tables id) batch (field plan RowSwitchGroups) 4))))
      (if (!= (field plan RowExpectedGroups) 0)
        (block
          (= done (call qdb_grouping_sets_dispatch
                    sets p (index tables id) batch (field plan RowExpectedGroups) 5))))
      (return #t)))

  ;; Folds `rows` into the table of `set` as that set's view, without the first
  ;; `skip` columns of `rows`. False when the table fails.
  (fun qdb_grouping_sets_fold
       ((var sets GroupingSetsState) (var set GroupingSet) (var rows <ref TRowSet>) (var skip i64))
       -> bool
    (block
      (var id = (field set Id))
      (var n = (field rows RowCount))
      (var ids = (cast (call qdb_alloc (* n (call builtin::sizeof (cast 0 <ptr i32>)))) <ptr i32>))
      (var r = 0)
      (while (< r n)
        (block
          (= ids [r] (cast id i32))
          (= r (+ r 1))))
      ;; All bits 0: every row NULL.
      (var mask_bytes = (call qdb_mask_bytes n))
      (var nulls = (cast (call qdb_alloc mask_bytes) <ptr u8>))
      (var b = 0)
      (while (< b mask_bytes)
        (block
          (= nulls [b] (: 0 u8))
          (= b (+ b 1))))
      (var count = (- (field rows ColumnCount) skip))
      (var columns =
        (cast (call qdb_alloc (* (+ count 1) (call builtin::sizeof (cast 0 <ptr TColumn>))))
              <ptr TColumn>))
      (field_assign (index columns 0) Data (cast ids <ptr i8>))
      (field_assign (index columns 0) DataBitOffset (: 0 i32))
      (field_assign (index columns 0) Mask (cast 0 <ptr u8>))
      (field_assign (index columns 0) MaskBitOffset (: 0 i32))
      (field_assign (index columns 0) Offsets (cast 0 <ptr i64>))
      (field_assign (index columns 0) OffsetWidth (: 0 u8))
      (field_assign (index columns 0) Dictionary (cast 0 <ptr StringDictionary>))
      (var source = (field rows Columns))
      (var grouped = (field set Grouped))
      (var c = 0)
      (while (< c count)
        (block
          (= columns [(+ c 1)] (index source (+ c skip)))
          (if (< c (field sets Keys))
            (block
              (if (== (index grouped c) 0)
                (block
                  (field_assign (index columns (+ c 1)) Mask nulls)
                  (field_assign (index columns (+ c 1)) MaskBitOffset (: 0 i32))))))
          (= c (+ c 1))))
      (var views =
        (cast (call qdb_alloc (call builtin::sizeof (cast 0 <ptr TRowSet>))) <ptr TRowSet>))
      (= views [0] rows)
      (field_assign (index views 0) Columns columns)
      (field_assign (index views 0) ColumnCount (+ count 1))
      (field_assign (index views 0) Destroy (cast 0 <ptr i64>))
      (field_assign (index views 0) Private (cast 0 <ptr i64>))
      (field_assign (index views 0) RefCount 1)
      (var tables = (field sets Tables))
      (var updated = (call qdb_grouping_sets_dispatch
                       sets (field set Program) (index tables id) (index views 0) 0 1))
      (call qdb_free (cast views <ptr i8>))
      (call qdb_free (cast columns <ptr i8>))
      (call qdb_free (cast nulls <ptr i8>))
      (call qdb_free (cast ids <ptr i8>))
      (if (< updated 0)
        (block (return #f)))
      (call qdb_grouping_sets_observe sets set)
      (return #t)))

  ;; Fills output with the groups of the next set and folds them into the sets
  ;; aggregated from it.
  (fun qdb_grouping_sets_emit ((var state <ptr u8>) (var output <ref TRowSet>)) -> i64
    (block
      (var states = (cast state <ptr GroupingSetsState>))
      (var sets = (index states 0))
      (var i = (field sets Emitted))
      (var all = (field sets Sets))
      (var set = (index all i))
      (var id = (field set Id))
      (var tables = (field sets Tables))
      (var finalized = 0)
      (if (== (field set Program) 1)
        (block (= finalized (call (field sets MergeFinalize) (index tables id) output)))
        (block (= finalized (call (field sets Finalize) (index tables id) output))))
      (if (< finalized 0)
        (block (return (call qdb_kernel_error))))
      (call qdb_observe_hash_released id)
      (var j = 0)
      (while (< j (field sets Count))
        (block
          (var subset = (index all j))
          (if (&& (== (field subset Parent) id) (> (field output RowCount) 0))
            (block
              (if (! (call qdb_grouping_sets_fold sets subset output 1))
                (block (return (call qdb_kernel_error))))))
          (= j (+ j 1))))
      (field_assign (index states 0) Emitted (+ i 1))
      (if (== (+ i 1) (field sets Count))
        (block (return (call qdb_kernel_finished))))
      (return (call qdb_kernel_has_output))))

  ;; Folds each batch of input 0 into the tables of the sets aggregated from the
  ;; input; at its end emits the sets. A table operation that fails returns
  ;; ERROR.
  (fun qdb_grouping_sets_execute
       ((var state <ptr u8>)
        (var port i64)
        (var input <ptr TRowSet>)
        (var output <ref TRowSet>)) -> i64
    (block
      (var states = (cast state <ptr GroupingSetsState>))
      (var sets = (index states 0))
      (if (== port (call qdb_kernel_no_input))
        (block
          (if (== (field sets Phase) 2)
            (block (return (call qdb_grouping_sets_emit state output))))
          (return (call qdb_kernel_need_input 0))))
      (if (== (field sets Phase) 0)
        (block
          (var all = (field sets Sets))
          (var i = 0)
          (while (< i (field sets Count))
            (block
              (var set = (index all i))
              (if (! (call qdb_grouping_sets_init sets set output))
                (block (return (call qdb_kernel_error))))
              (call qdb_grouping_sets_observe sets set)
              (= i (+ i 1))))
          (field_assign (index states 0) Phase 1)))
      (if (== (cast input i64) 0)
        (block
          (field_assign (index states 0) Phase 2)
          (return (call qdb_grouping_sets_emit state output))))
      (if (== (field (index input 0) RowCount) 0)
        (block (return (call qdb_kernel_need_input 0))))
      (var all = (field sets Sets))
      (var i = 0)
      (while (< i (field sets Count))
        (block
          (var set = (index all i))
          (if (< (field set Parent) 0)
            (block
              (if (! (call qdb_grouping_sets_fold sets set (index input 0) 0))
                (block (return (call qdb_kernel_error))))))
          (= i (+ i 1))))
      (return (call qdb_kernel_need_input 0)))))
