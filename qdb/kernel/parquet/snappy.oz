(block
  ;; Snappy decompression of one raw block, the format of Parquet's SNAPPY
  ;; pages (not the framing format): a varint of the uncompressed length, then
  ;; elements, each a literal of stream bytes or a copy of earlier output.
  ;; The stream is untrusted: a copy starts 1 to op bytes back, and nothing
  ;; outside the two buffers is read or written, so neither needs padding.

  (fun pq_load64 ((var base <ptr u8>) (var offset i64)) -> u64 (attrs inline)
    (block
      (var word = (cast (+ (cast base i64) offset) <ptr <vec u8 8>>))
      (return (bitcast (index word 0) u64))))

  (fun pq_at ((var base <ptr u8>) (var offset i64)) -> <ptr u8> (attrs inline)
    (block
      (return (cast (+ (cast base i64) offset) <ptr u8>))))

  (fun pq_move8 ((var to i64) (var from i64)) (attrs inline)
    (block
      (var target = (cast to <ptr <vec u8 8>>))
      (var source = (cast from <ptr <vec u8 8>>))
      (= target [0] (index source 0))))

  (fun pq_move16 ((var to i64) (var from i64)) (attrs inline)
    (block
      (var target = (cast to <ptr <vec u8 16>>))
      (var source = (cast from <ptr <vec u8 16>>))
      (= target [0] (index source 0))))

  ;; Copies exactly size bytes from the address `from` to `to`: bytes from less
  ;; than 16 bytes back, which may repeat, one by one.
  (fun pq_snappy_copy ((var to i64) (var from i64) (var size i64)) (attrs inline)
    (block
      (var at = 0)
      (if (&& (>= size 16) (|| (< to from) (>= (- to from) 16)))
        (block
          (while (< at (- size 16))
            (block
              (call pq_move16 (+ to at) (+ from at))
              (= at (+ at 16))))
          (call pq_move16 (+ to (- size 16)) (+ from (- size 16))))
        (block
          (var target = (cast to <ptr u8>))
          (var source = (cast from <ptr u8>))
          (while (< at size)
            (block
              (= target [at] (index source at))
              (= at (+ at 1))))))))

  ;; Decodes one element away from the ends: it reads up to 65 bytes of the
  ;; stream and writes up to 72 of the output. The kind and the length of an
  ;; element are hard to predict, so one that is neither long nor repeats itself
  ;; is decoded without a branch on them. Returns false, having done nothing,
  ;; for the rest: literals over 60 bytes, 4-byte offsets and corrupt copies.
  (fun pq_snappy_common ((var src <ptr u8>) (var in <ref i64>) (var dst <ptr u8>) (var out <ref i64>)) -> bool
       (attrs inline)
    (block
      (var ip = (+ in 0))
      (var op = (+ out 0))
      (var tag = (cast (index src ip) i64))
      (var kind = (& tag 3))
      (var is_literal = (== kind 0))
      (var is_short = (== kind 1))
      (var length = (if is_short (+ (& (>> tag 2) 7) 4) (+ (>> tag 2) 1)))
      ;; the offset: the `kind` bytes after the tag, and three bits of a short copy's tag
      (var next = (cast (call pq_load64 src (+ ip 1)) i64))
      (var offset = (+ (& next (- (<< 1 (* kind 8)) 1)) (if is_short (& (<< tag 3) 0x700) 0)))
      (var limit = (if is_literal 60 offset))
      (var to = (+ (cast dst i64) op))
      (if (|| (== kind 3) (|| (< limit length) (> offset op)))
        (block
          (if (|| (|| (== kind 3) is_literal) (|| (== offset 0) (> offset op))) (block (return #f)))
          ;; The copy repeats its last `offset` bytes. Each step doubles them until a word holds no
          ;; byte that it writes itself.
          (var left = length)
          (while (< offset 8)
            (block
              (call pq_move8 to (- to offset))
              (= to (+ to offset))
              (= left (- left offset))
              (= offset (* offset 2))))
          (while (> left 0)
            (block
              (call pq_move8 to (- to offset))
              (= to (+ to 8))
              (= left (- left 8)))))
        (block
          (var from = (if is_literal (+ (+ (cast src i64) ip) 1) (- to offset)))
          (var target = (cast to <ptr <vec u8 32>>))
          (var source = (cast from <ptr <vec u8 32>>))
          (= target [0] (index source 0))
          (if (> length 32) (block (= target [1] (index source 1))))))
      (= in (+ (+ ip 1) (if is_literal length kind)))
      (= out (+ op length))
      (return #t)))

  ;; The uncompressed length of a block, a varint of at most five bytes, or -1.
  ;; `begin` gets the position after it.
  (fun pq_snappy_length ((var src <ptr u8>) (var src_size i64) (var begin <ref i64>)) -> i64
    (block
      (var length = 0)
      (var ip = 0)
      (while (&& (< ip src_size) (< ip 5))
        (block
          (var byte = (cast (index src ip) i64))
          (= length (| length (<< (& byte 0x7F) (* ip 7))))
          (= ip (+ ip 1))
          (if (< byte 128)
            (block
              (= begin ip)
              (return length)))))
      (return -1)))

  ;; Decompresses src_size bytes of src into exactly dst_size bytes of dst.
  ;; Returns dst_size, or -1 for a corrupt stream or another length.
  (fun pq_snappy ((var src <ptr u8>) (var src_size i64) (var dst <ptr u8>) (var dst_size i64)) -> i64
    (block
      (var ip = 0)
      (if (!= (call pq_snappy_length src src_size ip) dst_size) (block (return -1)))
      (var op = 0)
      ;; the last positions where pq_snappy_common stays within both buffers
      (var ip_far = (- src_size 65))
      (var op_far = (- dst_size 72))
      (while (< ip src_size)
        (block
          (if (&& (<= ip ip_far) (<= op op_far))
            (block
              (if (call pq_snappy_common src ip dst op) (block continue))))
          ;; any element, exactly
          (var tag = (cast (index src ip) i64))
          (= ip (+ ip 1))
          (var kind = (& tag 3))
          (var length = (+ (>> tag 2) 1))
          ;; A literal over 60 bytes has its length less one in the 1 to 4 bytes after the tag, a copy
          ;; has its offset there. Read from the last byte: LLVM would vectorize a loop from the first.
          (var bytes = (if (== kind 0) (if (> length 60) (- length 60) 0) (if (== kind 3) 4 kind)))
          (if (> bytes (- src_size ip)) (block (return -1)))
          (var value = 0)
          (var i = bytes)
          (while (> i 0)
            (block
              (= i (- i 1))
              (= value (| (<< value 8) (cast (index src (+ ip i)) i64)))))
          (= ip (+ ip bytes))
          (var from = 0)
          (if (== kind 0)
            (block
              (if (> bytes 0) (block (= length (+ value 1))))
              (if (> length (- src_size ip)) (block (return -1)))
              (= from (+ (cast src i64) ip))
              (= ip (+ ip length)))
            (block
              ;; a one-byte offset has 3 more bits in the tag, next to a length of 4 to 11
              (if (== kind 1)
                (block
                  (= length (+ (& (>> tag 2) 7) 4))
                  (= value (| value (<< (>> tag 5) 8)))))
              (if (|| (== value 0) (> value op)) (block (return -1)))
              (= from (+ (cast dst i64) (- op value)))))
          (if (> length (- dst_size op)) (block (return -1)))
          (call pq_snappy_copy (+ (cast dst i64) op) from length)
          (= op (+ op length))))
      (if (!= op dst_size) (block (return -1)))
      (return op)))

  ;; Entry points of the native scan, called from C++. They take a page as it
  ;; is in the file.

  ;; The uncompressed length of a block, or -1 for a corrupt one. A page
  ;; without values may have no block at all.
  (fun qdb_parquet_snappy_length ((var src <ptr u8>) (var src_size i64)) -> i64
    (block
      (if (== src_size 0) (block (return 0)))
      (var begin = 0)
      (var length = (call pq_snappy_length src src_size begin))
      (if (> length 0x7FFFFFFF) (block (return -1)))
      (return length)))

  ;; Writes the dst_size bytes of a page: its `levels` bytes as they are, then
  ;; those of the block after them. Returns a negative number for a corrupt page.
  (fun qdb_parquet_snappy_page ((var src <ptr u8>) (var src_size i64) (var levels i64) (var dst <ptr u8>) (var dst_size i64)) -> i64
    (block
      (if (|| (> levels src_size) (> levels dst_size)) (block (return -1)))
      (call pq_snappy_copy (cast dst i64) (cast src i64) levels)
      (if (== levels dst_size) (block (return 0)))
      (return (call pq_snappy (call pq_at src levels) (- src_size levels) (call pq_at dst levels) (- dst_size levels))))))
