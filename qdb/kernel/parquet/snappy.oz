(block
  ;; Snappy decompression of one raw block, the format of Parquet's SNAPPY
  ;; pages (not the framing format): a varint of the uncompressed length, then
  ;; elements, each a literal of stream bytes or a copy of earlier output.
  ;; The stream is untrusted: every read stays within the stream, a copy
  ;; starts 1 to op bytes back and every write stays within the declared
  ;; length. Literals and copies from at least 16 bytes back move 16-byte
  ;; words, so up to 15 bytes past either end are touched: the chunk and the
  ;; decoder's page buffers have 64 padding bytes.

  ;; Copies length (at most 64) bytes from offset >= 16 bytes back. Each word
  ;; reads only bytes written before it, so overlapping copies repeat their
  ;; pattern. Both ends come from one pointer: pointer parameters are noalias.
  (fun pq_snappy_match ((var out <ptr u8>) (var at i64) (var offset i64) (var length i64))
       (attrs inline)
    (block
      (var to = (cast (call pq_at out at) <ptr <vec u8 16>>))
      (var from = (cast (call pq_at out (- at offset)) <ptr <vec u8 16>>))
      (= to [0] (index from 0))
      (if (> length 16)
        (block
          (= to [1] (index from 1))
          (if (> length 32)
            (block
              (= to [2] (index from 2))
              (if (> length 48) (block (= to [3] (index from 3))))))))))

  ;; Decompresses src_size bytes of src into exactly dst_size bytes of dst.
  ;; Returns dst_size, or -1 for a corrupt stream or another length.
  (fun pq_snappy ((var src <ptr u8>) (var src_size i64) (var dst <ptr u8>) (var dst_size i64)) -> i64
    (block
      ;; the uncompressed length: a varint of at most five bytes
      (var ip = 0)
      (var declared = 0)
      (var shift = 0)
      (var more = #t)
      (while more
        (block
          (if (|| (>= ip src_size) (> shift 28)) (block (return -1)))
          (var b = (cast (index src ip) i64))
          (= declared (| declared (<< (& b 127) shift)))
          (= ip (+ ip 1))
          (= shift (+ shift 7))
          (= more (>= b 128))))
      (if (!= declared dst_size) (block (return -1)))
      (var op = 0)
      (while (< ip src_size)
        (block
          (var tag = (cast (index src ip) i64))
          ;; the up to four bytes after the tag; ip < src_size keeps the
          ;; load within the padding
          (var next = (call pq_load64 src (+ ip 1)))
          (= ip (+ ip 1))
          (var length = (+ (>> tag 2) 1))
          (var kind = (& tag 3))
          (if (== kind 0)
            (block
              ;; a literal; lengths above 60 follow the tag in 1 to 4 bytes
              (if (> length 60)
                (block
                  (var bytes = (- length 60))
                  (if (< (- src_size ip) bytes) (block (return -1)))
                  (= length (+ (cast (& next (- (<< (: 1 u64) (cast (* bytes 8) u64)) (: 1 u64))) i64) 1))
                  (= ip (+ ip bytes))))
              (if (|| (> length (- src_size ip)) (> length (- dst_size op))) (block (return -1)))
              ;; one word for a short literal and the unrolled copies above
              ;; take 5% off the native decode time of TPC-H lineitem
              (if (<= length 16)
                (block
                  (var to = (cast (call pq_at dst op) <ptr <vec u8 16>>))
                  (var from = (cast (call pq_at src ip) <ptr <vec u8 16>>))
                  (= to [0] (index from 0)))
                (block (call pq_copy_bytes (call pq_at dst op) (call pq_at src ip) length)))
              (= ip (+ ip length))
              (= op (+ op length))
              continue))
          ;; copies: 1 byte of offset with 3 more bits and the length 4..11
          ;; in the tag, or 2 or 4 bytes of offset and the length 1..64
          (var offset = 0)
          (if (== kind 1)
            (block
              (if (>= ip src_size) (block (return -1)))
              (= length (+ (& (>> tag 2) 7) 4))
              (= offset (| (<< (>> tag 5) 8) (cast (& next (: 255 u64)) i64)))
              (= ip (+ ip 1))))
          (if (== kind 2)
            (block
              (if (< (- src_size ip) 2) (block (return -1)))
              (= offset (cast (& next (: 65535 u64)) i64))
              (= ip (+ ip 2))))
          (if (== kind 3)
            (block
              (if (< (- src_size ip) 4) (block (return -1)))
              (= offset (cast (& next (: 4294967295 u64)) i64))
              (= ip (+ ip 4))))
          (if (|| (|| (== offset 0) (> offset op)) (> length (- dst_size op))) (block (return -1)))
          (if (>= offset 16)
            (block (call pq_snappy_match dst op offset length))
            (block
              (var at = op)
              (var end = (+ op length))
              (while (< at end)
                (block
                  (= dst [at] (index dst (- at offset)))
                  (= at (+ at 1))))))
          (= op (+ op length))))
      (if (!= op dst_size) (block (return -1)))
      (return op))))
