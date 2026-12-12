(block
  (use qumirdb)

  ;; The aggregate stage. Its words (KernelParams.Words, AggregateStageWords):
  ;; the layout its table starts in (0 swiss, 1 rows), the swiss slots, the
  ;; groups a table in the row layout starts with, the groups at which a swiss
  ;; table that must grow moves to the row layout instead (0 never), the groups
  ;; that move sizes the rows for (0 twice the groups it moves), then the count
  ;; and the indices of the string metadata buffers of the table.
  ;;
  ;; It folds every batch of input 0 into its table and, at the end of the
  ;; input, emits the groups as one batch and finishes. The batch's owner
  ;; record comes from the Finalize entry point.

  ;; The state: the query's entry points, the table and the words. Dispatch
  ;; serves the table operations of EAggregateKernelOp (qdb/kernel/compiler.h);
  ;; Finalize turns the table into a batch and destroys it.
  (type AggregateState <struct
    (Dispatch <fnptr i64 (<ref HashTable> <ref TRowSet> i64 i64)>)
    (Finalize <fnptr i64 (<ref HashTable> <ref TRowSet>)>)
    (Table <ptr HashTable>)
    ;; 0 before the table is initialized, 1 while it folds batches, 2 once its
    ;; groups went out.
    (Phase i64)
    (Rows bool)
    (Slots i64)
    (InitialGroups i64)
    (RowSwitchGroups i64)
    (RowExpectedGroups i64)
    (StringBufferCount i64)
    (StringBuffers <ptr i64>)>)

  (fun qdb_aggregate_create
       ((var params <ptr KernelParams>)
        (var dispatch <fnptr i64 (<ref HashTable> <ref TRowSet> i64 i64)>)
        (var finalize <fnptr i64 (<ref HashTable> <ref TRowSet>)>)) -> <ptr u8>
    (block
      (var word_size = (call builtin::sizeof (cast 0 <ptr i64>)))
      (var table_size = (call builtin::sizeof (cast 0 <ptr HashTable>)))
      (var table = (cast (call qdb_alloc table_size) <ptr HashTable>))
      ;; The table operations expect a zeroed table.
      (var table_words = (cast table <ptr i64>))
      (var i = 0)
      (while (< i (/ table_size word_size))
        (block
          (= table_words [i] 0)
          (= i (+ i 1))))
      (var words = (field (index params 0) Words))
      (var state = (cast (call qdb_alloc (call builtin::sizeof (cast 0 <ptr AggregateState>)))
                         <ptr AggregateState>))
      (= state [0] (: (struct ((Dispatch dispatch) (Finalize finalize) (Table table) (Phase 0)
                               (Rows (== (index words 0) 1))
                               (Slots (index words 1))
                               (InitialGroups (index words 2))
                               (RowSwitchGroups (index words 3))
                               (RowExpectedGroups (index words 4))
                               (StringBufferCount (index words 5))
                               (StringBuffers
                                 (cast (+ (cast words i64) (* 6 word_size)) <ptr i64>))))
                      AggregateState))
      (return (cast state <ptr u8>))))

  ;; Initializes the table as the words plan it. `batch` is any rowset: these
  ;; operations do not read it. False when the table cannot be initialized.
  (fun qdb_aggregate_init ((var aggregate AggregateState) (var batch <ref TRowSet>)) -> bool
    (block
      (var table = (field aggregate Table))
      (var initialized = 0)
      (if (field aggregate Rows)
        (block
          (= initialized
             (call (field aggregate Dispatch)
               (index table 0) batch (field aggregate InitialGroups) 3)))
        (block
          (= initialized
             (call (field aggregate Dispatch) (index table 0) batch (field aggregate Slots) 0))))
      (if (== initialized 0)
        (block (return #f)))
      ;; These only set a field of the table.
      (if (!= (field aggregate RowSwitchGroups) 0)
        (block
          (= initialized
             (call (field aggregate Dispatch)
               (index table 0) batch (field aggregate RowSwitchGroups) 4))))
      (if (!= (field aggregate RowExpectedGroups) 0)
        (block
          (= initialized
             (call (field aggregate Dispatch)
               (index table 0) batch (field aggregate RowExpectedGroups) 5))))
      (return #t)))

  ;; Reports the table to the task's instrumentation, which measures its string
  ;; metadata buffers too.
  (fun qdb_aggregate_observe ((var aggregate AggregateState))
    (block
      (call qdb_observe_hash
        (field aggregate Table) 0 0
        (field aggregate StringBuffers) (field aggregate StringBufferCount))))

  ;; Folds each batch of input 0 into the table; at the end of the input fills
  ;; output with the groups and finishes. A table operation that fails returns
  ;; ERROR.
  (fun qdb_aggregate_execute
       ((var state <ptr u8>)
        (var port i64)
        (var input <ptr TRowSet>)
        (var output <ref TRowSet>)) -> i64
    (block
      (var aggregates = (cast state <ptr AggregateState>))
      (var aggregate = (index aggregates 0))
      ;; The call without input asks for the next output: the groups go out
      ;; with the end of the input.
      (if (== port (call qdb_kernel_no_input))
        (block
          (if (== (field aggregate Phase) 2)
            (block (return (call qdb_kernel_finished))))
          (return (call qdb_kernel_need_input 0))))
      (if (== (field aggregate Phase) 0)
        (block
          (if (! (call qdb_aggregate_init aggregate output))
            (block (return (call qdb_kernel_error))))
          (call qdb_aggregate_observe aggregate)
          (field_assign (index aggregates 0) Phase 1)))
      (var table = (field aggregate Table))
      (if (== (cast input i64) 0)
        (block
          (field_assign (index aggregates 0) Phase 2)
          (if (< (call (field aggregate Finalize) (index table 0) output) 0)
            (block (return (call qdb_kernel_error))))
          (call qdb_observe_hash_released 0)
          (return (call qdb_kernel_finished))))
      (if (< (call (field aggregate Dispatch) (index table 0) (index input 0) 0 1) 0)
        (block (return (call qdb_kernel_error))))
      (call qdb_aggregate_observe aggregate)
      (return (call qdb_kernel_need_input 0)))))
