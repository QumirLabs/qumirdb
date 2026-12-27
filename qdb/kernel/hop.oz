(block
  (pragma language overloads)

  ;; A window is a range of rows of its batch, which the host cuts as a view; these
  ;; kernels compute what a view cannot share.

  ;; The windows of a batch differ by this value, so each has a buffer of its own.
  (fun hop_fill_window_start [Value]
       ((var out <ptr Value>) (var rows i64) (var start i64)) -> void
    (block
      (var value = (cast start Value))
      (var i = 0)
      (while (< i rows)
        (block
          (= out [i] value)
          (= i (+ i 1))))))

  (fun hop_rebase_offsets [Offset]
       ((var offsets <ptr Offset>) (var rows i64) (var out <ptr Offset>)) -> void
    (block
      (var base = (index offsets 0))
      (var i = 0)
      (while (<= i rows)
        (block
          (= out [i] (- (index offsets i) base))
          (= i (+ i 1))))))

  (fun hop_rebase_string_offsets
       ((var offsets <ptr i8>) (var width i64) (var rows i64) (var out <ptr i8>)) -> void
    (block
      (if (== width 4)
        (block
          (call hop_rebase_offsets (cast offsets <ptr i32>) rows (cast out <ptr i32>)))
        (block
          (call hop_rebase_offsets (cast offsets <ptr i64>) rows (cast out <ptr i64>))))))

  ;; Whether row r is selected and has a time, by the Selection of its batch and the
  ;; Mask of its time column, either of them null.
  (fun hop_row_kept
       ((var selection <ptr u8>) (var mask <ptr u8>) (var mask_offset i64) (var r i64)) -> bool
    (block
      (var keep = #t)
      (if (!= (cast selection i64) 0)
        (block (= keep (!= (index selection r) (: 0 u8)))))
      ;; The mask bit of an unselected row is undefined: read it only for a selected one.
      ;; Eager & of bytes, as both sides are total.
      (if (!= (& (cast keep u8) (cast (!= (cast mask i64) 0) u8)) (: 0 u8))
        (block (= keep (call bitoff mask r mask_offset))))
      (return keep)))

  ;; One pass over the rows HOP windows: their count, and in `sorted` whether their
  ;; times never go down.
  (fun hop_scan_rows [Value]
       ((var batch <ptr TRowSet>) (var time_column i64) (var sorted <ref bool>)
        (var type_witness <ptr Value>)) -> i64
    (block
      (var rs = (index batch 0))
      (var rows = (field rs RowCount))
      (var selection = (field rs Selection))
      (var columns = (field rs Columns))
      (var time = (index columns time_column))
      (var mask = (field time Mask))
      (var mask_offset = (cast (field time MaskBitOffset) i64))
      (var times = (cast (cast (field time Data) i64) <ptr Value>))
      (var last = (cast 0 Value))
      (var down = (: 0 u8))
      (var kept = 0)
      (var r = 0)
      (while (< r rows)
        (block
          (if (call hop_row_kept selection mask mask_offset r)
            (block
              (var at = (index times r))
              ;; Eager & of bytes, as both comparisons are total.
              (= down (| down (& (cast (> kept 0) u8) (cast (< at last) u8))))
              (= last at)
              (= kept (+ kept 1))))
          (= r (+ r 1))))
      (= sorted (== down (: 0 u8)))
      (return kept)))

  ;; The ids are those of batch 0 of a store (sort_rowids.oz), which the sort's
  ;; row-id sort and materializer read.
  (fun hop_select_rows
       ((var batch <ptr TRowSet>) (var time_column i64) (var row_ids <ptr i64>)) -> i64
    (block
      (var rs = (index batch 0))
      (var rows = (field rs RowCount))
      (var selection = (field rs Selection))
      (var columns = (field rs Columns))
      (var time = (index columns time_column))
      (var mask = (field time Mask))
      (var mask_offset = (cast (field time MaskBitOffset) i64))
      (var kept = 0)
      (var r = 0)
      (while (< r rows)
        (block
          (if (call hop_row_kept selection mask mask_offset r)
            (block
              (= row_ids [kept] r)
              (= kept (+ kept 1))))
          (= r (+ r 1))))
      (return kept)))
)
