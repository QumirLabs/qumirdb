(block
  (use qumirdb)

  ;; The row join stage (#298), an equi-join on the row join table
  ;; (kernel/join/join_rows.oz): input port 0 is the left input, port 1 the right
  ;; one. The build input is appended to an arena of rows until it ends, then the
  ;; table is built once over the arena and every probe batch is looked up and its
  ;; matches gathered while it is alive. A probe batch gives all its output rows:
  ;; an outer join streams its preserved side, padding the rows without a match.
  ;; Only a SEMI/ANTI join that builds its left side marks the build rows the
  ;; probes match and emits them, by their marks, once the probe input ends.
  ;;
  ;; Its slots are the query's entry points: Init makes an empty arena; Append adds
  ;; the build rows with a valid key to it, AppendNullKeys those with a NULL key to
  ;; the arena no table indexes; Build makes the table; Probe looks up the rows
  ;; [first, end) of a batch and appends their pairs; EmitByMark appends the rows of
  ;; an arena that the marks select; Materialize gathers the output rows of the
  ;; pairs; Measure sizes a batch.
  ;; EmitByMark is null unless the join emits by mark, AppendNullKeys unless
  ;; it is an ANTI join that does. The appends copy the strings of the rows to the
  ;; owned arena, so every build batch is given back once it is appended.
  ;;
  ;; Its words (KernelParams.Words): the build port; the probe bytes it may hold
  ;; while it builds; the key count k, the k build key columns, the k probe key
  ;; columns; the width of each probe column for Measure.
  ;;
  ;; The build input comes first, but while it has no batch the join takes and holds
  ;; probe batches, so the probe pipeline does not wait for a slow build. With the
  ;; held bytes at the budget, or the probe input ended, it asks for the build input
  ;; only. That cannot close a cycle of waits: every lane of the join builds the same
  ;; side and takes its batches whatever it holds, so nothing blocks the build input.
  (type RowJoinState <struct
    (Params <ptr KernelParams>)
    (Init <fnptr void (<ref RowArena>)>)
    (Append <fnptr bool (<ref RowArena> <ref TRowSet> <ptr i64>
                         <ref <ptr <ptr u8>>> <ref i64> <ref i64>)>)
    (AppendNullKeys <fnptr bool (<ref RowArena> <ref TRowSet> <ptr i64>
                                 <ref <ptr <ptr u8>>> <ref i64> <ref i64>)>)
    (Build <fnptr bool (<ref RowTable> <ref RowArena>)>)
    (Probe <fnptr bool (<ref RowTable> <ref RowScratch> <ref TRowSet> i64 i64 <ptr i64> <ref PairBuffer> <ptr i8>)>)
    (EmitByMark <fnptr bool (<ref RowArena> <ref PairBuffer>)>)
    (Materialize <fnptr i64 (<ref PairBuffer> <ref TRowSet> i64 i64 <ref TRowSet>)>)
    (Measure <fnptr void (<ref TRowSet> <ptr i64> <ptr i64>)>)
    (BuildPort i64)
    (HoldBytes i64)
    (BuildKeys <ptr i64>)
    (ProbeKeys <ptr i64>)
    (ProbeWidths <ptr i64>)
    (Arena RowArena)
    ;; The NULL-key build rows of an ANTI join.
    (NullKeys RowArena)
    (Table RowTable)
    (Scratch RowScratch)
    ;; The owned arena of both arenas' strings (owned_blocks.oz).
    (OwnedBlocks <ptr <ptr u8>>)
    (OwnedBlockCount i64)
    (OwnedBlockCapacity i64)
    ;; The held probe batches, the next one to probe, their bytes; a batch's rows and bytes.
    (Held JoinStore)
    (HeldNext i64)
    (HeldBytes i64)
    (Measured <ptr i64>)
    (Pairs PairBuffer)
    ;; The next pair to materialize.
    (Cursor i64)
    ;; The probed batch the pending pairs read, null for none.
    (Probed <ptr TRowSet>)
    (ProbedKept bool)
    (BuildDone bool)
    (ProbeDone bool)
    (MarksEmitted bool)>)

  (fun qdb_row_join_create
       ((var params <ptr KernelParams>)
        (var init <fnptr void (<ref RowArena>)>)
        (var append <fnptr bool (<ref RowArena> <ref TRowSet> <ptr i64>
                                 <ref <ptr <ptr u8>>> <ref i64> <ref i64>)>)
        (var append_null_keys <fnptr bool (<ref RowArena> <ref TRowSet> <ptr i64>
                                           <ref <ptr <ptr u8>>> <ref i64> <ref i64>)>)
        (var build <fnptr bool (<ref RowTable> <ref RowArena>)>)
        (var probe <fnptr bool (<ref RowTable> <ref RowScratch> <ref TRowSet> i64 i64 <ptr i64> <ref PairBuffer> <ptr i8>)>)
        (var emit_by_mark <fnptr bool (<ref RowArena> <ref PairBuffer>)>)
        (var materialize <fnptr i64 (<ref PairBuffer> <ref TRowSet> i64 i64 <ref TRowSet>)>)
        (var measure <fnptr void (<ref TRowSet> <ptr i64> <ptr i64>)>)) -> <ptr u8>
    (block
      (var words = (field (index params 0) Words))
      (var word_bytes = (call builtin::sizeof (cast 0 <ptr i64>)))
      (var key_bytes = (* (index words 2) word_bytes))
      (var build_keys = (+ (cast words i64) (* 3 word_bytes)))
      ;; Zeroed: nothing is built, held, probed or pending.
      (var states = (cast (call qdb_alloc_zeroed (call builtin::sizeof (cast 0 <ptr RowJoinState>)))
                          <ptr RowJoinState>))
      (field_assign (index states 0) Params params)
      (field_assign (index states 0) Init init)
      (field_assign (index states 0) Append append)
      (field_assign (index states 0) AppendNullKeys append_null_keys)
      (field_assign (index states 0) Build build)
      (field_assign (index states 0) Probe probe)
      (field_assign (index states 0) EmitByMark emit_by_mark)
      (field_assign (index states 0) Materialize materialize)
      (field_assign (index states 0) Measure measure)
      (field_assign (index states 0) BuildPort (index words 0))
      (field_assign (index states 0) HoldBytes (index words 1))
      (field_assign (index states 0) BuildKeys (cast build_keys <ptr i64>))
      (field_assign (index states 0) ProbeKeys (cast (+ build_keys key_bytes) <ptr i64>))
      (field_assign (index states 0) ProbeWidths (cast (+ build_keys (* 2 key_bytes)) <ptr i64>))
      (field_assign (index states 0) Measured (cast (call qdb_alloc (* 2 word_bytes)) <ptr i64>))
      (call init (field (index states 0) Arena))
      (call init (field (index states 0) NullKeys))
      (return (cast states <ptr u8>))))

  ;; Appends a build batch, which the rows do not point into: it is given back.
  (fun qdb_row_join_append ((var st <ref RowJoinState>) (var input <ptr TRowSet>)) -> bool
    (block
      (if (! (call (field st Append) (field st Arena) (index input 0) (field st BuildKeys)
               (field st OwnedBlocks) (field st OwnedBlockCount) (field st OwnedBlockCapacity)))
        (block (return #f)))
      (if (!= (cast (field st AppendNullKeys) i64) 0)
        (block
          (return (call (field st AppendNullKeys) (field st NullKeys) (index input 0) (field st BuildKeys)
                    (field st OwnedBlocks) (field st OwnedBlockCount) (field st OwnedBlockCapacity)))))
      (return #t)))

  ;; Builds the table over the arena once the build input ends.
  (fun qdb_row_join_build ((var st <ref RowJoinState>)) -> bool
    (block
      (if (! (call (field st Build) (field st Table) (field st Arena)))
        (block (return #f)))
      (field_assign st BuildDone #t)
      (var capacity = (field (field st Table) Capacity))
      (var rows = (+ (field (field st Arena) Rows) (field (field st NullKeys) Rows)))
      ;; 8 bytes an entry; the owned strings in chunks after a 24-byte header.
      (var bytes = (+ (* capacity 8) (* rows (field (field st Arena) RowBytes))))
      (var blocks = (field st OwnedBlocks))
      (var i = 0)
      (while (< i (field st OwnedBlockCount))
        (block
          (var header = (cast (index blocks i) <ptr i64>))
          (= bytes (+ bytes 24 (index header 1)))
          (= i (+ i 1))))
      (call qdb_observe_build_table (field st BuildPort) (field (field st Table) Keys) capacity bytes)
      (return #t)))

  ;; Holds a probe batch until the table is built. All its rows count for the
  ;; budget, the unselected ones too: they are what it keeps alive.
  (fun qdb_row_join_hold ((var st <ref RowJoinState>) (var input <ptr TRowSet>))
    (block
      (var rows = (index input 0))
      (field_assign rows Selection (cast 0 <ptr u8>))
      (var measured = (field st Measured))
      (call (field st Measure) rows (field st ProbeWidths) measured)
      (field_assign st HeldBytes (+ (field st HeldBytes) (index measured 1)))
      (var stored = (call qdb_join_store (field st Held) input (- 1 (field st BuildPort))))))

  ;; Looks batch up; its pairs read it until they are materialized.
  (fun qdb_row_join_probe ((var st <ref RowJoinState>) (var batch <ptr TRowSet>) (var kept bool)) -> bool
    (block
      (field_assign st Probed batch)
      (field_assign st ProbedKept kept)
      (var params = (field st Params))
      ;; A chunk of rows at a time: the scratch of a chunk, 48 bytes and a key per row, has
      ;; to stay in the core's own cache from pass to pass and leave most of it to the table.
      ;; A call itself costs the time of a few rows. The loop is here and not in the generated
      ;; function, where its variables would push those of the passes out of the registers.
      (var rows = (field (index batch 0) RowCount))
      (var first = 0)
      (while (< first rows)
        (block
          (var end = (+ first 1024))
          (if (< rows end) (block (= end rows)))
          (if (! (call (field st Probe) (field st Table) (field st Scratch) (index batch 0) first end
                   (field st ProbeKeys) (field st Pairs) (field (index params 0) Strings)))
            (block (return #f)))
          (= first end)))
      (return #t)))

  ;; Takes the next batch of port, or its end: false when a slot fails.
  (fun qdb_row_join_read ((var st <ref RowJoinState>) (var port i64) (var input <ptr TRowSet>)) -> bool
    (block
      (var ended = (== (cast input i64) 0))
      (if (== port (field st BuildPort))
        (block
          (if ended
            (block (return (call qdb_row_join_build st))))
          (return (call qdb_row_join_append st input))))
      (if ended
        (block
          (field_assign st ProbeDone #t)
          (return #t)))
      (if (field st BuildDone)
        (block (return (call qdb_row_join_probe st input #f))))
      (call qdb_row_join_hold st input)
      (return #t)))

  ;; Appends the build rows the marks select, the NULL keys of an ANTI join too.
  (fun qdb_row_join_emit_marks ((var st <ref RowJoinState>)) -> bool
    (block
      (field_assign st MarksEmitted #t)
      (if (! (call (field st EmitByMark) (field st Arena) (field st Pairs)))
        (block (return #f)))
      (return (call (field st EmitByMark) (field st NullKeys) (field st Pairs)))))

  ;; Gives back the probed batch once its pairs are out.
  (fun qdb_row_join_end_probed ((var st <ref RowJoinState>))
    (block
      (field_assign (field st Pairs) Count 0)
      (field_assign st Cursor 0)
      (if (field st ProbedKept)
        (block (call qdb_join_give_back (field st Probed) (- 1 (field st BuildPort)))))
      (field_assign st Probed (cast 0 <ptr TRowSet>))
      (field_assign st ProbedKept #f)))

  ;; Fills output with the next rows, if any, and returns the next status.
  (fun qdb_row_join_next ((var st <ref RowJoinState>) (var output <ref TRowSet>)) -> i64
    (block
      (var build_port = (field st BuildPort))
      (if (! (field st BuildDone))
        (block
          (if (|| (field st ProbeDone) (>= (field st HeldBytes) (field st HoldBytes)))
            (block (return (call qdb_kernel_need_input build_port))))
          (return (call qdb_kernel_prefer_input build_port))))
      (var filled = #f)
      (while #t
        (block
          (if (< (field st Cursor) (field (field st Pairs) Count))
            (block
              (if filled
                (block (return (call qdb_kernel_has_output))))
              ;; One output batch per call, so the consumer reads it while it is
              ;; cache-warm: all the matches of a large probe batch, gathered at
              ;; once, would evict each other. Pairs of marked rows read no probed
              ;; batch.
              (var probed = (field st Probed))
              (var produced =
                (call (field st Materialize) (field st Pairs) (index probed 0) (field st Cursor) 16384 output))
              (if (<= produced 0)
                (block (return (call qdb_kernel_error))))
              (field_assign st Cursor (+ (field st Cursor) produced))
              (= filled #t))
            (block
              (call qdb_row_join_end_probed st)
              (var held = (field st HeldNext))
              (if (< held (field (field st Held) Count))
                (block
                  (if filled
                    (block (return (call qdb_kernel_has_output))))
                  (field_assign st HeldNext (+ held 1))
                  (var kept = (field (field st Held) Kept))
                  (if (! (call qdb_row_join_probe st (index kept held) #t))
                    (block (return (call qdb_kernel_error)))))
                (block
                  (if (! (field st ProbeDone))
                    (block (return (call qdb_kernel_need_input (- 1 build_port)))))
                  (if (|| (field st MarksEmitted) (== (cast (field st EmitByMark) i64) 0))
                    (block (return (call qdb_kernel_finished))))
                  (if (! (call qdb_row_join_emit_marks st))
                    (block (return (call qdb_kernel_error))))))))))
      (return (call qdb_kernel_finished))))

  ;; Takes a watermark of port (EKernelFlush). Every pair reads a probe batch, so the bound of
  ;; the probe input holds for the output once no batch taken before it waits for the table.
  ;; The build input carries none.
  (fun qdb_row_join_flush
       ((var state <ptr u8>)
        (var port i64)
        (var bound u64)
        (var output <ref TRowSet>)) -> i64
    (block
      (var states = (cast state <ptr RowJoinState>))
      (if (== port (field (index states 0) BuildPort))
        (block (call qdb_kernel_fail "row join: a watermark on the build input")))
      (if (< (field (index states 0) HeldNext) (field (field (index states 0) Held) Count))
        (block (return (call qdb_kernel_flush_held))))
      (return (call qdb_kernel_flush_passed))))

  (fun qdb_row_join_execute
       ((var state <ptr u8>)
        (var port i64)
        (var input <ptr TRowSet>)
        (var output <ref TRowSet>)) -> i64
    (block
      (var states = (cast state <ptr RowJoinState>))
      (if (!= port (call qdb_kernel_no_input))
        (block
          (if (! (call qdb_row_join_read (index states 0) port input))
            (block (return (call qdb_kernel_error))))))
      (var status = (call qdb_row_join_next (index states 0) output))
      ;; A probed batch whose pairs outlast this call stays for the next ones.
      (var probed = (field (index states 0) Probed))
      (if (&& (!= (cast probed i64) 0) (! (field (index states 0) ProbedKept)))
        (block
          (field_assign (index states 0) Probed (call qdb_join_keep probed (- 1 (field (index states 0) BuildPort))))
          (field_assign (index states 0) ProbedKept #t)))
      (return status))))
