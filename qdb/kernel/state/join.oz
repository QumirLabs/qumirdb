(block
  (use qumirdb)

  ;; The hash join stage (#298) on the symmetric join table: input port 0 is the
  ;; left input, port 1 the right one. Its slots are the query's entry points,
  ;; one per role: Init makes both sides' tables; UpdateLeft/UpdateRight store a
  ;; batch of a side (a SEMI/ANTI join stores only the right keys), probing the
  ;; other side's table; StreamLeft/StreamRight probe a batch against the other
  ;; side without storing it; Finalize emits what the tables decide once both
  ;; inputs end (unmatched rows of an outer join, the left rows of a SEMI/ANTI
  ;; join); FinalizeStream emits the build rows a stream marked or left unmarked;
  ;; Materialize gathers the output rows of the pairs the other roles emit;
  ;; Destroy frees a side's table. Finalize is null for an inner join, and
  ;; FinalizeStream for an inner and a FULL one, which never call them.
  ;;
  ;; Its words (KernelParams.Words): the kind (0 inner, 1 LEFT/RIGHT/FULL,
  ;; 2 LEFT SEMI/ANTI), the build side (0 none: the adaptive symmetric build,
  ;; 1 left, 2 right), the key count k, the k left key columns, the k right key
  ;; columns. Create decodes them into the state once; execute reads only the state.
  ;;
  ;; Ports are read one at a time. A build side is read to its end, then the
  ;; other side streams against it. Without a build side the join prefers the side
  ;; with fewer stored rows and streams the rest of the other side once one side
  ;; ends; an outer join without a build side stores both, for the unmatched rows.
  ;; A SEMI/ANTI join without a build side stores the left rows, then the right
  ;; keys, then emits the left rows the keys select.
  ;;
  ;; A stored batch is kept until no pair to come reads its side; a probed batch until
  ;; the outputs of its pairs are filled, one output per call. A side that starts to
  ;; stream gives back its batches and its table, as only the other side is read
  ;; then; the tables left go once both inputs end and Finalize has read them. A
  ;; role that fails fails the join: execute returns ERROR from then on.

  ;; The batches of one side, indexable by the batch index of a row id.
  (type JoinStore <struct
    (Batches <ptr TRowSet>)
    ;; The kept batch of each entry, for its release.
    (Kept <ptr <ptr TRowSet>>)
    (Count i64)
    (Capacity i64)
    (Rows i64)
    (LastRows i64)>)

  (type JoinState <struct
    (Params <ptr KernelParams>)
    (Init <fnptr bool (<ref HashTable> <ref HashTable> i64)>)
    (UpdateLeft <fnptr bool (<ref HashTable> <ref HashTable> <ref TRowSet> i64 <ref PairBuffer>
                             <ptr TRowSet> <ptr TRowSet> <ptr i8> <ptr i64> <ptr i64>)>)
    (UpdateRight <fnptr bool (<ref HashTable> <ref HashTable> <ref TRowSet> i64 <ref PairBuffer>
                              <ptr TRowSet> <ptr TRowSet> <ptr i8> <ptr i64> <ptr i64>)>)
    (StreamLeft <fnptr bool (<ref HashTable> <ref HashTable> <ref TRowSet> i64 <ref PairBuffer>
                             <ptr TRowSet> <ptr TRowSet> <ptr i8> <ptr i64> <ptr i64>)>)
    (StreamRight <fnptr bool (<ref HashTable> <ref HashTable> <ref TRowSet> i64 <ref PairBuffer>
                              <ptr TRowSet> <ptr TRowSet> <ptr i8> <ptr i64> <ptr i64>)>)
    (Finalize <fnptr bool (<ref HashTable> <ref HashTable> <ref PairBuffer>)>)
    (FinalizeStream <fnptr bool (<ref HashTable> <ref HashTable> <ref PairBuffer>)>)
    (Materialize <fnptr i64 (<ref PairBuffer> <ptr TRowSet> <ptr TRowSet> <ref TRowSet>
                             <ref TRowSet> i64 i64 <ref TRowSet>)>)
    (Destroy <fnptr void (<ref HashTable>)>)
    (Left <ptr HashTable>)
    (Right <ptr HashTable>)
    (Pairs <ptr PairBuffer>)
    (LeftStore <ptr JoinStore>)
    (RightStore <ptr JoinStore>)
    (Kind i64)
    (Build i64)
    (LeftKeys <ptr i64>)
    (RightKeys <ptr i64>)
    (LeftDone bool)
    (RightDone bool)
    ;; 0 while storing, 1 while streaming the left input, 2 the right one.
    (Mode i64)
    (Finalized bool)
    (Failed bool)
    ;; The next pair to materialize.
    (Cursor i64)
    ;; The probed batch the pending pairs read, null for none; kept once its
    ;; pairs outlast the call that probed it.
    (Stream <ptr TRowSet>)
    (StreamPort i64)
    (StreamKept bool)>)

  (fun qdb_join_create
       ((var params <ptr KernelParams>)
        (var init <fnptr bool (<ref HashTable> <ref HashTable> i64)>)
        (var update_left <fnptr bool (<ref HashTable> <ref HashTable> <ref TRowSet> i64 <ref PairBuffer>
                                      <ptr TRowSet> <ptr TRowSet> <ptr i8> <ptr i64> <ptr i64>)>)
        (var update_right <fnptr bool (<ref HashTable> <ref HashTable> <ref TRowSet> i64 <ref PairBuffer>
                                       <ptr TRowSet> <ptr TRowSet> <ptr i8> <ptr i64> <ptr i64>)>)
        (var stream_left <fnptr bool (<ref HashTable> <ref HashTable> <ref TRowSet> i64 <ref PairBuffer>
                                      <ptr TRowSet> <ptr TRowSet> <ptr i8> <ptr i64> <ptr i64>)>)
        (var stream_right <fnptr bool (<ref HashTable> <ref HashTable> <ref TRowSet> i64 <ref PairBuffer>
                                       <ptr TRowSet> <ptr TRowSet> <ptr i8> <ptr i64> <ptr i64>)>)
        (var finalize <fnptr bool (<ref HashTable> <ref HashTable> <ref PairBuffer>)>)
        (var finalize_stream <fnptr bool (<ref HashTable> <ref HashTable> <ref PairBuffer>)>)
        (var materialize <fnptr i64 (<ref PairBuffer> <ptr TRowSet> <ptr TRowSet> <ref TRowSet>
                                     <ref TRowSet> i64 i64 <ref TRowSet>)>)
        (var destroy <fnptr void (<ref HashTable>)>)) -> <ptr u8>
    (block
      (var words = (field (index params 0) Words))
      (var word_bytes = (call builtin::sizeof (cast 0 <ptr i64>)))
      (var left_keys = (cast (+ (cast words i64) (* 3 word_bytes)) <ptr i64>))
      (var right_keys = (cast (+ (cast left_keys i64) (* (index words 2) word_bytes)) <ptr i64>))
      (var table_bytes = (call builtin::sizeof (cast 0 <ptr HashTable>)))
      (var store_bytes = (call builtin::sizeof (cast 0 <ptr JoinStore>)))
      (var left = (cast (call qdb_alloc_zeroed table_bytes) <ptr HashTable>))
      (var right = (cast (call qdb_alloc_zeroed table_bytes) <ptr HashTable>))
      (var pairs = (cast (call qdb_alloc_zeroed (call builtin::sizeof (cast 0 <ptr PairBuffer>)))
                         <ptr PairBuffer>))
      (var state = (cast (call qdb_alloc (call builtin::sizeof (cast 0 <ptr JoinState>)))
                         <ptr JoinState>))
      (= state [0] (: (struct (
        (Params params)
        (Init init)
        (UpdateLeft update_left)
        (UpdateRight update_right)
        (StreamLeft stream_left)
        (StreamRight stream_right)
        (Finalize finalize)
        (FinalizeStream finalize_stream)
        (Materialize materialize)
        (Destroy destroy)
        (Left left)
        (Right right)
        (Pairs pairs)
        (LeftStore (cast (call qdb_alloc_zeroed store_bytes) <ptr JoinStore>))
        (RightStore (cast (call qdb_alloc_zeroed store_bytes) <ptr JoinStore>))
        (Kind (index words 0))
        (Build (index words 1))
        (LeftKeys left_keys)
        (RightKeys right_keys)
        (LeftDone #f)
        (RightDone #f)
        (Mode 0)
        (Finalized #f)
        (Failed #f)
        (Cursor 0)
        (Stream (cast 0 <ptr TRowSet>))
        (StreamPort 0)
        (StreamKept #f))) JoinState))
      ;; The initial capacity of each side's table.
      (if (call init (index left 0) (index right 0) 256)
        (block (call qdb_join_observe (index state 0)))
        (block (field_assign (index state 0) Failed #t)))
      (return (cast state <ptr u8>))))

  ;; The hash tables of both sides, for the task's instrumentation.
  (fun qdb_join_observe ((var st <ref JoinState>))
    (block
      (var none = (cast 0 <ptr i64>))
      (call qdb_observe_hash (field st Left) 0 1 none 0)
      (call qdb_observe_hash (field st Right) 1 1 none 0)))

  ;; Keeps a lent batch of port past the call.
  (fun qdb_join_keep ((var batch <ptr TRowSet>) (var port i64)) -> <ptr TRowSet>
    (block
      (var kept = (call qdb_kernel_keep batch))
      (call qdb_observe_retained kept port)
      (return kept)))

  (fun qdb_join_give_back ((var kept <ptr TRowSet>) (var port i64))
    (block
      (call qdb_observe_released kept port)
      (call qdb_kernel_release kept)))

  ;; Keeps batch of port as the next batch of store; returns its batch index.
  (fun qdb_join_store ((var store <ref JoinStore>) (var batch <ptr TRowSet>) (var port i64)) -> i64
    (block
      (var count = (field store Count))
      (if (== count (field store Capacity))
        (block
          (var capacity = (* 2 count))
          (if (< capacity 8)
            (block (= capacity 8)))
          (var rowset_bytes = (call builtin::sizeof (cast 0 <ptr TRowSet>)))
          (var pointer_bytes = (call builtin::sizeof (cast 0 <ptr <ptr TRowSet>>)))
          (field_assign store Batches
            (cast (call qdb_realloc (cast (field store Batches) <ptr i8>)
                    (* count rowset_bytes) (* capacity rowset_bytes))
                  <ptr TRowSet>))
          (field_assign store Kept
            (cast (call qdb_realloc (cast (field store Kept) <ptr i8>)
                    (* count pointer_bytes) (* capacity pointer_bytes))
                  <ptr <ptr TRowSet>>))
          (field_assign store Capacity capacity)))
      (var kept = (call qdb_join_keep batch port))
      (var batches = (field store Batches))
      (= batches [count] (index kept 0))
      (var kept_batches = (field store Kept))
      (= kept_batches [count] kept)
      (field_assign store Count (+ count 1))
      (var rows = (field (index kept 0) RowCount))
      (field_assign store Rows (+ (field store Rows) rows))
      (field_assign store LastRows rows)
      (return count)))

  ;; Gives back the stored batches of port.
  (fun qdb_join_release_store ((var st <ref JoinState>) (var port i64))
    (block
      (var store = (field st LeftStore))
      (if (== port 1)
        (block (= store (field st RightStore))))
      (var kept = (field (index store 0) Kept))
      (var i = 0)
      (while (< i (field (index store 0) Count))
        (block
          (call qdb_join_give_back (index kept i) port)
          (= i (+ i 1))))
      (field_assign (index store 0) Count 0)))

  ;; Frees the table of port's side.
  (fun qdb_join_free_table ((var st <ref JoinState>) (var port i64))
    (block
      (var table = (field st Left))
      (if (== port 1)
        (block (= table (field st Right))))
      (call (field st Destroy) (index table 0))
      (call qdb_observe_hash_released port)))

  ;; Whether the join streams a side once the other ends: not an outer join
  ;; without a build side, which keeps both for the unmatched rows, nor a
  ;; SEMI/ANTI join without one, which stores the left rows and the right keys.
  (fun qdb_join_streams ((var st <ref JoinState>)) -> bool
    (block
      (return (|| (== (field st Kind) 0) (!= (field st Build) 0)))))

  ;; The status that asks for the next input, before both end.
  (fun qdb_join_ask ((var st <ref JoinState>)) -> i64
    (block
      (var mode = (field st Mode))
      (if (!= mode 0)
        (block (return (call qdb_kernel_need_input (- mode 1)))))
      (if (field st LeftDone)
        (block (return (call qdb_kernel_need_input 1))))
      (if (field st RightDone)
        (block (return (call qdb_kernel_need_input 0))))
      (var build = (field st Build))
      (if (== build 1)
        (block (return (call qdb_kernel_need_input 0))))
      (if (== build 2)
        (block (return (call qdb_kernel_need_input 1))))
      (if (== (field st Kind) 2)
        (block (return (call qdb_kernel_need_input 0))))
      ;; The symmetric build prefers the side with fewer stored rows, unless its
      ;; last batch would take it past the other. The partitions of one join prefer
      ;; different sides, so none may wait for its own: see KernelPreferInput.
      (var left_stores = (field st LeftStore))
      (var right_stores = (field st RightStore))
      (var left_store = (index left_stores 0))
      (var right_store = (index right_stores 0))
      (var left_rows = (field left_store Rows))
      (var right_rows = (field right_store Rows))
      (var left_last = (field left_store LastRows))
      (var right_last = (field right_store LastRows))
      (if (<= left_rows right_rows)
        (block
          (if (&& (> left_last 0) (>= (+ left_rows left_last) right_rows))
            (block (return (call qdb_kernel_prefer_input 1))))
          (return (call qdb_kernel_prefer_input 0))))
      (if (&& (> right_last 0) (>= (+ right_rows right_last) left_rows))
        (block (return (call qdb_kernel_prefer_input 0))))
      (return (call qdb_kernel_prefer_input 1))))

  ;; Runs a store or stream role over batch.
  (fun qdb_join_step
       ((var st <ref JoinState>)
        (var step <fnptr bool (<ref HashTable> <ref HashTable> <ref TRowSet> i64 <ref PairBuffer>
                               <ptr TRowSet> <ptr TRowSet> <ptr i8> <ptr i64> <ptr i64>)>)
        (var batch <ref TRowSet>)
        (var batch_idx i64))
    (block
      (var left = (field st Left))
      (var right = (field st Right))
      (var pairs = (field st Pairs))
      (var left_store = (field st LeftStore))
      (var right_store = (field st RightStore))
      (var params = (field st Params))
      (var stepped =
        (call step (index left 0) (index right 0) batch batch_idx (index pairs 0)
          (field (index left_store 0) Batches) (field (index right_store 0) Batches)
          (field (index params 0) Strings) (field st LeftKeys) (field st RightKeys)))
      (if (! stepped)
        (block (field_assign st Failed #t)))))

  ;; Takes the next batch of port.
  (fun qdb_join_read ((var st <ref JoinState>) (var port i64) (var input <ptr TRowSet>))
    (block
      (var semi = (== (field st Kind) 2))
      (if (== (field st Mode) (+ port 1))
        (block
          (if (== port 0)
            (block (call qdb_join_step st (field st StreamLeft) (index input 0) -1))
            (block (call qdb_join_step st (field st StreamRight) (index input 0) -1)))
          (field_assign st Stream input)
          (field_assign st StreamPort port)
          (field_assign st StreamKept #f))
        (block
          (if (== port 0)
            (block
              (var left_store = (field st LeftStore))
              (var left_idx = (call qdb_join_store (index left_store 0) input 0))
              (var left_batches = (field (index left_store 0) Batches))
              (call qdb_join_step st (field st UpdateLeft) (index left_batches left_idx) left_idx))
            (block
              (if semi
                ;; Only the right keys.
                (block (call qdb_join_step st (field st UpdateRight) (index input 0) -1))
                (block
                  (var right_store = (field st RightStore))
                  (var right_idx = (call qdb_join_store (index right_store 0) input 1))
                  (var right_batches = (field (index right_store 0) Batches))
                  (call qdb_join_step st (field st UpdateRight)
                    (index right_batches right_idx) right_idx)))))
          (call qdb_join_observe st)
          ;; Storing a SEMI/ANTI side probes nothing.
          (if semi
            (block
              (var pairs = (field st Pairs))
              (field_assign (index pairs 0) Count 0)))))))

  ;; Streams port from now on. Its probes read only the other side, and the pairs
  ;; of its stored batches are materialized: its batches and its table go.
  (fun qdb_join_stream ((var st <ref JoinState>) (var port i64))
    (block
      (field_assign st Mode (+ port 1))
      (call qdb_join_release_store st port)
      (call qdb_join_free_table st port)))

  ;; Ends port; the other side streams against it, if the join streams.
  (fun qdb_join_end ((var st <ref JoinState>) (var port i64))
    (block
      (if (== port 0)
        (block
          (field_assign st LeftDone #t)
          (if (&& (! (field st RightDone)) (call qdb_join_streams st))
            (block (call qdb_join_stream st 1))))
        (block
          (field_assign st RightDone #t)
          (if (&& (! (field st LeftDone)) (call qdb_join_streams st))
            (block (call qdb_join_stream st 0)))))))

  ;; Emits the rows the tables decide once both inputs end: unmatched rows of an
  ;; outer join, the left rows a SEMI/ANTI join selects.
  (fun qdb_join_finalize ((var st <ref JoinState>))
    (block
      (var kind = (field st Kind))
      (var build = (field st Build))
      ;; A SEMI/ANTI join that streams its left input emits it as it probes.
      (if (|| (== kind 0) (&& (== kind 2) (== build 2)))
        (block (return)))
      (var left = (field st Left))
      (var right = (field st Right))
      (var pairs = (field st Pairs))
      (var finalized = #f)
      ;; A streamed join has no table of the other side; its build rows carry
      ;; matched marks instead.
      (if (== build 0)
        (block (= finalized (call (field st Finalize) (index left 0) (index right 0) (index pairs 0))))
        (block
          (= finalized
            (call (field st FinalizeStream) (index left 0) (index right 0) (index pairs 0)))))
      (if (! finalized)
        (block (field_assign st Failed #t)))))

  ;; Fills output with the next pairs, at most JoinOutputBatchRows (1024).
  (fun qdb_join_materialize ((var st <ref JoinState>) (var output <ref TRowSet>))
    (block
      (var left_store = (field st LeftStore))
      (var right_store = (field st RightStore))
      (var pairs = (field st Pairs))
      (var left_batches = (field (index left_store 0) Batches))
      (var right_batches = (field (index right_store 0) Batches))
      ;; Pairs of a probed batch read it through batch index -1.
      (var stream_left = left_batches)
      (var stream_right = right_batches)
      (var stream = (field st Stream))
      (if (!= (cast stream i64) 0)
        (block
          (if (== (field st StreamPort) 0)
            (block (= stream_left stream))
            (block (= stream_right stream)))))
      (var cursor = (field st Cursor))
      (var produced =
        (call (field st Materialize) (index pairs 0) left_batches right_batches
          (index stream_left 0) (index stream_right 0) cursor 1024 output))
      (if (<= produced 0)
        (block
          (field_assign st Failed #t)
          (return)))
      (field_assign st Cursor (+ cursor produced))))

  ;; Fills output with the next pairs, if any, and returns the next status.
  (fun qdb_join_next ((var st <ref JoinState>) (var output <ref TRowSet>)) -> i64
    (block
      (var pairs = (field st Pairs))
      (var filled = #f)
      (while #t
        (block
          (if (< (field st Cursor) (field (index pairs 0) Count))
            (block
              ;; Once both inputs end, the pending pairs are unmatched left rows, then
              ;; right ones: a side none of them reads gives back its batches.
              (if (field st Finalized)
                (block
                  (var row_ids = (field (index pairs 0) Data))
                  (if (== (index row_ids (* 2 (field st Cursor))) -1)
                    (block (call qdb_join_release_store st 0)))
                  (if (== (index row_ids (- (* 2 (field (index pairs 0) Count)) 1)) -1)
                    (block (call qdb_join_release_store st 1)))))
              (if filled
                (block (return (call qdb_kernel_has_output))))
              (call qdb_join_materialize st output)
              (if (field st Failed)
                (block (return (call qdb_kernel_error))))
              (= filled #t))
            (block
              (field_assign (index pairs 0) Count 0)
              (field_assign st Cursor 0)
              (var stream = (field st Stream))
              (if (field st StreamKept)
                (block (call qdb_join_give_back stream (field st StreamPort))))
              (field_assign st Stream (cast 0 <ptr TRowSet>))
              (field_assign st StreamKept #f)
              (if (! (&& (field st LeftDone) (field st RightDone)))
                (block (return (call qdb_join_ask st))))
              (if (field st Finalized)
                (block
                  (call qdb_join_release_store st 0)
                  (call qdb_join_release_store st 1)
                  (call qdb_free (cast (field (index pairs 0) Data) <ptr i8>))
                  (field_assign (index pairs 0) Data (cast 0 <ptr i64>))
                  (return (call qdb_kernel_finished))))
              (field_assign st Finalized #t)
              (call qdb_join_finalize st)
              ;; The pairs to come read only the stored batches.
              (call qdb_join_free_table st 0)
              (call qdb_join_free_table st 1)
              (if (field st Failed)
                (block (return (call qdb_kernel_error))))))))
      (return (call qdb_kernel_finished))))

  (fun qdb_join_execute
       ((var state <ptr u8>)
        (var port i64)
        (var input <ptr TRowSet>)
        (var output <ref TRowSet>)) -> i64
    (block
      (var states = (cast state <ptr JoinState>))
      (if (field (index states 0) Failed)
        (block (return (call qdb_kernel_error))))
      (if (!= port (call qdb_kernel_no_input))
        (block
          (if (== (cast input i64) 0)
            (block (call qdb_join_end (index states 0) port))
            (block (call qdb_join_read (index states 0) port input)))))
      (if (field (index states 0) Failed)
        (block (return (call qdb_kernel_error))))
      (var status = (call qdb_join_next (index states 0) output))
      ;; A probed batch whose pairs outlast this call stays for the next ones.
      (var stream = (field (index states 0) Stream))
      (if (&& (!= (cast stream i64) 0) (! (field (index states 0) StreamKept)))
        (block
          (field_assign (index states 0) Stream
            (call qdb_join_keep stream (field (index states 0) StreamPort)))
          (field_assign (index states 0) StreamKept #t)))
      (return status))))
