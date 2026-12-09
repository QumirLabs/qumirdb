(block
  (pragma language overloads)

  ;; Key ranges of a runtime filter's build lane, which jt_key_range (generated
  ;; in join_gen.cpp) widens by each batch. ranges holds the (min, max) i64 pair
  ;; of each join key, as TRuntimeFilterKeyRange; (i64 max, i64 min) while no
  ;; key was seen. Scans skip the row groups whose min/max statistics miss it,
  ;; as small materialized aggregates skip blocks (Lang et al., "Data Blocks",
  ;; SIGMOD 2016).

  ;; A key the range cannot describe: every value may match.
  (fun jt_unbounded_key_range ((var ranges <ptr i64>) (var key i64)) -> void
    (block
      (= ranges [(* key 2)] (- (: -9223372036854775807 i64) 1))
      (= ranges [(+ (* key 2) 1)] (: 9223372036854775807 i64))))

  ;; Widens the range of `key` by the selected rows of col. A NULL matches
  ;; only under IS NOT DISTINCT FROM, where it leaves the key unbounded.
  (fun jt_widen_key_range [Value] ((var col <ref TColumn>) (var selection <ptr u8>) (var rows i64)
                                   (var ranges <ptr i64>) (var key i64) (var nulls_equal bool)
                                   (var witness <ptr Value>)) -> void
    (block
      (var values = (cast (cast (field col Data) i64) <ptr Value>))
      (var mask = (field col Mask))
      (var mask_offset = (cast (field col MaskBitOffset) i64))
      (var lo = (index ranges (* key 2)))
      (var hi = (index ranges (+ (* key 2) 1)))
      (var row = 0)
      (while (< row rows)
        (block
          (if (|| (== (cast selection i64) 0) (!= (index selection row) (: 0 u8)))
            (block
              (var valid = (|| (== (cast mask i64) 0) (call bitoff mask row mask_offset)))
              (if (&& (! valid) nulls_equal)
                (block
                  (call jt_unbounded_key_range ranges key)
                  (return)))
              (if valid
                (block
                  (var value = (cast (index values row) i64))
                  (if (< value lo) (block (= lo value)))
                  (if (> value hi) (block (= hi value)))))))
          (= row (+ row 1))))
      (= ranges [(* key 2)] lo)
      (= ranges [(+ (* key 2) 1)] hi))))
