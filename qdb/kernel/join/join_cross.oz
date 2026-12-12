(block
  ;; Nested-loop join: every selected row of the streamed batch is compared with
  ;; every selected row of the buffered store, and a pair matches when
  ;; jt_residual_filter accepts it (the default accepts every pair, a cross
  ;; product). Matches and unmatched rows are emitted as canonical
  ;; (left_id, right_id) pairs into PairBuffer, -1 standing for the absent side and
  ;; batch index -1 for the streamed batch; materialization is shared with
  ;; equi-join through jt_materialize. The generated cross_join_emit_left fixes the
  ;; emission flags of the join type.

  (fun xj_selected ((var batch <ref TRowSet>) (var row i64)) -> bool
    (block
      (var selection = (field batch Selection))
      (if (== (cast selection i64) (: 0 i64))
        (block (return #t)))
      (return (!= (index selection row) (: 0 u8)))))

  (fun xj_row_id ((var batch_idx i64) (var row i64)) -> i64
    (block
      (return (+ (<< batch_idx (: 32 i64)) (& row (: 4294967295 i64))))))

  ;; Joins the streamed left batch with the right store.
  ;; emit_pairs pushes every match (inner and outer joins). emit_matched and
  ;; emit_unmatched push the left row once with no right side when it has a
  ;; match (SEMI) or has none (ANTI, and the NULL padding of LEFT / FULL).
  ;; track_right flags each matched right row by its ordinal in the store, so
  ;; xj_emit_unmatched_right can pad the right rows no left row matched.
  (fun xj_emit ((var batch <ref TRowSet>)
                (var right_store <ptr TRowSet>)
                (var right_batch_count i64)
                (var right_matched <ptr u8>)
                (var pairs <ref PairBuffer>)
                (var arena <ptr i8>)
                (var emit_pairs bool)
                (var emit_matched bool)
                (var emit_unmatched bool)
                (var track_right bool)) -> bool
    (block
      ;; The residual reads the left row from batch.
      (var no_store = (cast 0 <ptr TRowSet>))
      ;; Without pairs or right flags, the first match decides the left row.
      (var first_match_decides = (&& (! emit_pairs) (! track_right)))
      (var l i64)
      (= l 0)
      (while (< l (field batch RowCount))
        (block
          (if (call xj_selected batch l)
            (block
              (var left_id = (call xj_row_id -1 l))
              (var matched = #f)
              (var scanning = #t)
              (var ordinal i64)
              (= ordinal 0)
              (var rb i64)
              (= rb 0)
              (while (&& scanning (< rb right_batch_count))
                (block
                  (var right_batch = (index right_store rb))
                  (var r i64)
                  (= r 0)
                  (while (&& scanning (< r (field right_batch RowCount)))
                    (block
                      (if (call xj_selected right_batch r)
                        (block
                          (var right_id = (call xj_row_id rb r))
                          (if (call jt_residual_filter no_store right_store arena
                                batch right_batch left_id right_id)
                            (block
                              (= matched #t)
                              (= scanning (! first_match_decides))
                              (if emit_pairs
                                (block
                                  (if (! (call pb_push pairs left_id right_id))
                                    (block (return #f)))))
                              (if track_right
                                (block (= right_matched [ordinal] (: 1 u8))))))))
                      (= ordinal (+ ordinal 1))
                      (= r (+ r 1))))
                  (= rb (+ rb 1))))
              (if (|| (&& matched emit_matched) (&& (! matched) emit_unmatched))
                (block
                  (if (! (call pb_push pairs left_id -1))
                    (block (return #f)))))))
          (= l (+ l 1))))
      (return #t)))

  ;; Inner join that streams the right input: pairs the selected rows of the
  ;; batch with every selected row of the buffered left store. An inner join has
  ;; no kernel residual and flags no rows, so right_matched and arena, parameters
  ;; of the slot, go unused. The pairs keep the canonical (left_id, right_id) order.
  (fun xj_emit_right ((var batch <ref TRowSet>)
                      (var left_store <ptr TRowSet>)
                      (var left_batch_count i64)
                      (var right_matched <ptr u8>)
                      (var pairs <ref PairBuffer>)
                      (var arena <ptr i8>)) -> bool
    (block
      (var r i64)
      (= r 0)
      (while (< r (field batch RowCount))
        (block
          (if (call xj_selected batch r)
            (block
              (var right_id = (call xj_row_id -1 r))
              (var lb i64)
              (= lb 0)
              (while (< lb left_batch_count)
                (block
                  (var left_batch = (index left_store lb))
                  (var l i64)
                  (= l 0)
                  (while (< l (field left_batch RowCount))
                    (block
                      (if (call xj_selected left_batch l)
                        (block
                          (if (! (call pb_push pairs (call xj_row_id lb l) right_id))
                            (block (return #f)))))
                      (= l (+ l 1))))
                  (= lb (+ lb 1))))))
          (= r (+ r 1))))
      (return #t)))

  ;; After the last left batch: pads every selected right row that no left
  ;; row matched with a NULL left side (RIGHT / FULL).
  (fun xj_emit_unmatched_right ((var right_store <ptr TRowSet>)
                                (var right_batch_count i64)
                                (var right_matched <ptr u8>)
                                (var pairs <ref PairBuffer>)) -> bool
    (block
      (var ordinal i64)
      (= ordinal 0)
      (var rb i64)
      (= rb 0)
      (while (< rb right_batch_count)
        (block
          (var right_batch = (index right_store rb))
          (var r i64)
          (= r 0)
          (while (< r (field right_batch RowCount))
            (block
              (if (&& (call xj_selected right_batch r)
                      (== (index right_matched ordinal) (: 0 u8)))
                (block
                  (if (! (call pb_push pairs -1 (call xj_row_id rb r)))
                    (block (return #f)))))
              (= ordinal (+ ordinal 1))
              (= r (+ r 1))))
          (= rb (+ rb 1))))
      (return #t))))
