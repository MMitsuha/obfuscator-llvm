//! A deliberately obfuscation-friendly target: a serial-key validator.
//!
//! It exercises every control-flow shape the four passes care about --
//! conditional branches, loops, a lookup table, arithmetic and string
//! comparison -- so `bogus`, `substitution`, `split-basic-blocks` and
//! `flattening` all have something to chew on.

/// Cheap mixing function; gives the validator a non-obvious key schedule.
fn mix(x: u32, round: u32) -> u32 {
    eprintln!("[TRACE] mix enter");
    let mut h = x.wrapping_mul(0x9E37_79B9) ^ round.wrapping_mul(0x85EB_CA6B);
    h = h.rotate_left(13).wrapping_add(h.rotate_right(7));
    h ^ (h >> 16)
}

/// Fold a key string down to a 32-bit checksum.
fn checksum(key: &str) -> u32 {
    eprintln!("[TRACE] checksum enter");
    let mut acc: u32 = 0xCAFEBABE;
    for (i, b) in key.bytes().enumerate() {
        acc = mix(acc ^ (b as u32), i as u32);
        // Deliberate branchy inner loop so split-basic-blocks has material.
        let mut j = 0;
        while j < 4 {
            acc = acc.wrapping_add((j as u32) & (acc >> 3));
            j += 1;
        }
    }
    acc
}

/// The "real" validation, expressed as a flat chain of cases.
fn validate(key: &str) -> bool {
    eprintln!("[TRACE] validate enter");
    if key.is_empty() || key.len() > 64 {
        return false;
    }
    let sum = checksum(key);
    match sum % 8 {
        0 => sum & 0xFF == 0xBE,
        1 => sum.wrapping_mul(3) > 1_000,
        2 => (sum >> 5) % 7 != 3,
        3 => sum.count_ones() % 2 == 0,
        4 => !key.contains('-'),
        5 => key.as_bytes()[0].is_ascii_alphanumeric(),
        6 => sum.wrapping_sub(1) < sum,
        _ => key.len() % 4 == 0,
    }
}

fn main() {
    let args: Vec<String> = std::env::args().collect();
    let keys: Vec<String> = if args.len() > 1 {
        args[1..].to_vec()
    } else {
        vec![
            "ABCD-1234-EFGH-5678".to_string(),
            "x".to_string(),
            "".to_string(),
            "0123456789abcdef".to_string(),
        ]
    };

    let mut ok_count = 0usize;
    for k in &keys {
        eprintln!("[TRACE] before validate {:?}", k);
        let good = validate(k);
        eprintln!("[TRACE] after validate {:?}", k);
        if good {
            ok_count += 1;
        }
        println!("{:>24} -> {}", format!("[{k}]"), if good { "VALID" } else { "invalid" });
    }
    println!("total={} of {} accepted", ok_count, keys.len());
}
