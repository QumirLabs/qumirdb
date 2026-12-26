(block
  (use qumirdb)

  ;; The nested-loop join stage (#298), of a join without equi-keys: input port 0 is
  ;; the left input, port 1 the right one. It reads the buffered input to its end
  ;; and keeps it, then streams the other: an Emit call compares a batch of it with
  ;; all the buffered rows.
  ;;
  ;; Its slots are the query's functions. EmitLeft and EmitRight append the
  ;; pairs of a streamed batch of that side, whose row ids have batch index -1;
  ;; EmitRight is null but for an inner join. PadRight appends the right rows no
  ;; left row matched, once the left input ends; null but for RIGHT and FULL.
  ;; Materialize gathers the output rows of the pairs.
  ;;
  ;; Its words (KernelParams.Words): the streamed port; 1 when a left row without a
  ;; match still makes an output row (LEFT, FULL, ANTI); the rows of an output batch.
  ;;
  ;; A streamed batch is kept only while pairs of it are left for the next calls,
  ;; the buffered ones until the join finishes.

  (type CrossJoinState <struct
    (Params <ptr KernelParams>)
    ;; The slot of the streamed side.
    (Emit <fnptr bool (<ref TRowSet> <ptr TRowSet> i64 <ptr u8> <ref PairBuffer> <ptr i8>)>)
    (PadRight <fnptr bool (<ptr TRowSet> i64 <ptr u8> <ref PairBuffer>)>)
    (Materialize <fnptr i64 (<ref PairBuffer> <ptr TRowSet> <ptr TRowSet> <ref TRowSet>
                             <ref TRowSet> i64 i64 <ref TRowSet>)>)
    (StreamPort i64)
    (PadsLeft bool)
    (BatchRows i64)
    (Buffered JoinStore)
    ;; A flag per buffered row for PadRight, else null.
    (RightMatched <ptr u8>)
    (Pairs PairBuffer)
    ;; The next pair to materialize.
    (Cursor i64)
    ;; The batch the pending pairs read, null for none.
    (Stream <ptr TRowSet>)
    (StreamKept bool)
    ;; 0 reads the buffered input, 1 the streamed one, 2 only outputs.
    (Phase i64)>)

  (fun qdb_cross_join_create
       ((var params <ptr KernelParams>)
        (var emit_left <fnptr bool (<ref TRowSet> <ptr TRowSet> i64 <ptr u8> <ref PairBuffer> <ptr i8>)>)
        (var emit_right <fnptr bool (<ref TRowSet> <ptr TRowSet> i64 <ptr u8> <ref PairBuffer> <ptr i8>)>)
        (var pad_right <fnptr bool (<ptr TRowSet> i64 <ptr u8> <ref PairBuffer>)>)
        (var materialize <fnptr i64 (<ref PairBuffer> <ptr TRowSet> <ptr TRowSet> <ref TRowSet>
                                     <ref TRowSet> i64 i64 <ref TRowSet>)>)) -> <ptr u8>
    (block
      (var words = (field (index params 0) Words))
      (var stream_port = (index words 0))
      (var emit = emit_left)
      (if (== stream_port 1)
        (block (= emit emit_right)))
      ;; Zeroed: nothing is buffered, pending or streamed, and the phase is 0.
      (var states = (cast (call qdb_alloc_zeroed (call builtin::sizeof (cast 0 <ptr CrossJoinState>)))
                          <ptr CrossJoinState>))
      (field_assign (index states 0) Params params)
      (field_assign (index states 0) Emit emit)
      (field_assign (index states 0) PadRight pad_right)
      (field_assign (index states 0) Materialize materialize)
      (field_assign (index states 0) StreamPort stream_port)
      (field_assign (index states 0) PadsLeft (!= (index words 1) 0))
      (field_assign (index states 0) BatchRows (index words 2))
      (return (cast states <ptr u8>))))

  ;; Takes the next batch of port, or its end: false when a slot fails.
  (fun qdb_cross_join_read ((var st <ref CrossJoinState>) (var port i64) (var input <ptr TRowSet>)) -> bool
    (block
      (var ended = (== (cast input i64) 0))
      (var pads_right = (!= (cast (field st PadRight) i64) 0))
      (if (!= port (field st StreamPort))
        (block
          (if (! ended)
            (block
              (var index = (call qdb_join_store (field st Buffered) input port))
              (return #t)))
          (field_assign st Phase 1)
          (if pads_right
            (block
              (field_assign st RightMatched
                (cast (call qdb_alloc_zeroed (field (field st Buffered) Rows)) <ptr u8>))))
          (return #t)))
      (var batches = (field (field st Buffered) Batches))
      (var count = (field (field st Buffered) Count))
      (if ended
        (block
          (field_assign st Phase 2)
          (if pads_right
            (block (return (call (field st PadRight) batches count (field st RightMatched) (field st Pairs)))))
          (return #t)))
      (if (&& (== (field (field st Buffered) Rows) 0) (! (field st PadsLeft)))
        (block (return #t)))
      (field_assign st Stream input)
      (var params = (field st Params))
      (return (call (field st Emit) (index input 0) batches count (field st RightMatched)
                (field st Pairs) (field (index params 0) Strings)))))

  ;; Fills output with the next pairs, if any, and returns the next status.
  (fun qdb_cross_join_next ((var st <ref CrossJoinState>) (var output <ref TRowSet>)) -> i64
    (block
      (var stream = (field st Stream))
      (var stream_port = (field st StreamPort))
      (if (< (field st Cursor) (field (field st Pairs) Count))
        (block
          ;; The row ids of one side all read the streamed batch, those of the other
          ;; the buffered ones, so each side gets both.
          (var batches = (field (field st Buffered) Batches))
          (var produced =
            (call (field st Materialize) (field st Pairs) batches batches
              (index stream 0) (index stream 0) (field st Cursor) (field st BatchRows) output))
          (if (<= produced 0)
            (block (return (call qdb_kernel_error))))
          (field_assign st Cursor (+ (field st Cursor) produced))))
      (if (< (field st Cursor) (field (field st Pairs) Count))
        (block
          (if (&& (!= (cast stream i64) 0) (! (field st StreamKept)))
            (block
              (field_assign st Stream (call qdb_join_keep stream stream_port))
              (field_assign st StreamKept #t)))
          (return (call qdb_kernel_has_output))))
      (field_assign (field st Pairs) Count 0)
      (field_assign st Cursor 0)
      (if (field st StreamKept)
        (block (call qdb_join_give_back stream stream_port)))
      (field_assign st Stream (cast 0 <ptr TRowSet>))
      (field_assign st StreamKept #f)
      (if (== (field st Phase) 0)
        (block (return (call qdb_kernel_need_input (- 1 stream_port)))))
      (if (== (field st Phase) 1)
        (block (return (call qdb_kernel_need_input stream_port))))
      (call qdb_join_release_batches (field st Buffered) (- 1 stream_port))
      (call qdb_free (cast (field st RightMatched) <ptr i8>))
      (call qdb_free (cast (field (field st Pairs) Data) <ptr i8>))
      (return (call qdb_kernel_finished))))

  ;; Takes a watermark of port (EKernelFlush). Every pair reads a streamed batch, and the host
  ;; reads the streamed input only once the buffered one ended: the bound of the streamed input
  ;; holds for the output. The buffered input carries none.
  (fun qdb_cross_join_flush
       ((var state <ptr u8>)
        (var port i64)
        (var bound u64)
        (var output <ref TRowSet>)) -> i64
    (block
      (var states = (cast state <ptr CrossJoinState>))
      (if (!= port (field (index states 0) StreamPort))
        (block (call qdb_kernel_fail "cross join: a watermark on the buffered input")))
      (return (call qdb_kernel_flush_passed))))

  (fun qdb_cross_join_execute
       ((var state <ptr u8>)
        (var port i64)
        (var input <ptr TRowSet>)
        (var output <ref TRowSet>)) -> i64
    (block
      (var states = (cast state <ptr CrossJoinState>))
      (if (!= port (call qdb_kernel_no_input))
        (block
          (if (! (call qdb_cross_join_read (index states 0) port input))
            (block (return (call qdb_kernel_error))))))
      (return (call qdb_cross_join_next (index states 0) output)))))
