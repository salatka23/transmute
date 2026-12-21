    // Called after any checked store. Only the saved operands and result
    // survive a helper call, so derive fresh NZCV here, including for XADD
    // and CMPXCHG. Scratch x9..12 are caller-saved.
    bool inline_status(Op op, U bits, U left, U right, U value) {
        const bool logic = op == Op::Test || op == Op::And || op == Op::Or || op == Op::Xor;
        const bool plus = op == Op::Add || op == Op::Inc;
        const bool partial = op == Op::Inc || op == Op::Dec;
        if (!logic && !plus && op != Op::Sub && op != Op::Cmp && op != Op::Dec && op != Op::Neg) return false;
        if (bits != 8 && bits != 16 && bits != 32 && bits != 64) return false;

        load(9,cpu,flags_at);
        // Align the guest sign bit with N. Shifting both operands by the
        // same amount preserves carry, signed overflow and the zero test.
        const U shift = bits < 32 ? 32 - bits : 0;
        if (logic) {
            rr(0x2b000000 | (shift << 10),zr,zr,value,bits == 64); // CMN ZR,value,LSL #shift
            imm(11,0x811); // Logical operations clear OF, AF and CF.
            rr(0x0a200000,9,9,11); // BIC
        } else {
            if (shift) rr(0x2a000000 | (shift << 10),11,zr,left,false); // LSL
            const U flags = plus ? 0x2b000000 : 0x6b000000; // ADDS / SUBS
            rr(flags | (shift << 10),zr,shift ? 11 : left,right,bits == 64);
        }
        emit(0xd53b420a); // MRS x10,NZCV
        if (!logic) {
            if (!partial) {
                if (plus) emit(0xb35d7549); // BFXIL x9,x10,#29,#1 (C)
                else {
                    emit(0x1a9f27eb); // CSET w11,LO (borrow)
                    insert(9,11,1,0);
                }
            }
            emit(0x1a9f77eb); // CSET w11,VS
            insert(9,11,1,11);

            // Carry/borrow into bit 4 is bit 4 of left ^ right ^ result.
            // INC/DEC have an implicit right operand of 1.
            rr(0x4a000000,11,left,value,false);
            if (!partial) rr(0x4a000000,11,11,right,false);
            extract(11,11,1,4);
            insert(9,11,1,4);
        }
        extract(10,10,2,30);
        insert(9,10,2,6); // N:Z -> SF:ZF

        // Fold the low byte into bit 0. EON makes even parity true.
        rr(0x4a400000 | (4 << 10),12,value,value,false);
        rr(0x4a400000 | (2 << 10),12,12,12,false);
        rr(0x4a600000 | (1 << 10),12,12,12,false);
        insert(9,12,1,2);
        store(9,cpu,flags_at);
        return true;
    }
