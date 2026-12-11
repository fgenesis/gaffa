#include "mlir.h"
#include "serialio.h"
#include "valstore.h"
#include "hashfunc.h"
#include "strings.h"
#include "gc.h"

struct MLWriter
{
    MLWriter(GC& gc) : gc(gc) {}
    PodArray<byte> arr;
    GC& gc;

    ~MLWriter()
    {
        arr.dealloc(gc);
    }

    void write(int x)
    {
        byte *dst;
        size_t oldsz = arr.sz;
        if(oldsz + 8 > arr.cap)
            dst = arr.alloc_n(gc, 32);
        else
            dst = arr.data() + arr.sz;

        u32 done = vu128enc(dst, zigzagenc(x));
        printf("%08X -> %08X -> %u\n", x, zigzagenc(x), done);
        arr.sz = oldsz + done;
    }

    void flush(BufSink *sk)
    {
        sk->Write(sk, arr.data(), arr.size());
        arr.sz = 0;
    }
};

struct MLDumper
{
    MLDumper(GC& gc) : tree(gc), dbg(gc), vals(gc) {}
    ~MLDumper() { q.dealloc(tree.gc); }
    Queue<const MLNode*> q;
    MLWriter tree;
    MLWriter dbg;
    ValStore vals;
};

struct MLSig
{
    // Exclude ML_LIST
    enum { Fields = _ML_MAX - 1, SigSize = 1 + ((Fields + 1) / 2) };
    uhash hash;

    MLSig()
    {
        byte sig[SigSize];
        size_t w = 0;
        sig[w++] = _ML_MAX;
        size_t t = 1;
        for(unsigned i = 1; i < _ML_MAX; ++i)
        {
            MLCmd cmd = (MLCmd)i;
            t <<= 4u;
            t |= !!mlirIsStmt(cmd) | (mlirNumParams(cmd) << 1u) | (mlirNumChildren(cmd) << 2u);
            if(t > 0xff)
            {
                sig[w++] = (byte)t;
                t = 1;
            }
        }
        if(t > 1)
            sig[w++] = (byte)t;

        hash = fnv1aHash(&sig[0], sizeof(sig));
    }

};

static const MLSig mlsig;


static void mlirDumpNode(MLDumper& dump, const MLNode *node, size_t idx)
{
    MLCmd cmd = (MLCmd)node->m.cmd;
    printf("dump mlir %u (cmd %u)\n", (unsigned)idx, node->m.cmd);

    size_t nch = 0;

    // special cases
    switch(cmd)
    {
        case _ML_VAL:
            dump.tree.write(ML_CONST);
            dump.tree.write(dump.vals.put(node->val));
            return;

        case _ML_EMPTY: // "nothing" is an empty list
            dump.tree.write(0);
            return;

        case ML_LIST:
            nch = node->list.len;
            if(nch == 1) // Skip lists that have exactly 1 child and emit that child in place of the list
                goto dochildren;
            // It's intentionally impossible to construct lists of length 1
            dump.tree.write(nch ? -(int)(nch - 1) : 0);
            break;

        default:
            nch = mlirNumChildren(cmd);
            dump.tree.write(cmd);
            break;

        case _ML_DEAD:
            unreachable();
    }

    // params follow directly after the enum type
    if(size_t nparams = mlirNumParams(cmd))
        for(size_t i = 0; i < nparams; ++i)
            dump.tree.write(node->m.p[i]);
    if(cmd == ML_FUNC)
        dump.tree.write(node->m.flags);

    // dump each child. via queue because that way all child nodes for any node are sequential in memory,
    // plus there's no way that while decoding deep nesting could cause a stack overflow.
    if(nch)
    {
dochildren:
        const MLNode *c = node->firstChild();
        for(size_t i = 0; i < nch; ++i)
            dump.q.push(dump.vals.gc, &c[i]);
    }
}

void MLIR::dump(BufSink *sk, const StringPool& sp, Options options) const
{
    MLDumper dump(sp.gc);

    const bool debuginfo = !infos.empty() && !(options & STRIP_DEBUGINFO);
    const MLNode * const root = nodes.data();
    const MLNode *node = root;
    for(;;)
    {
        mlirDumpNode(dump, node, node - root);

        if(debuginfo)
        {
            size_t idx = indexOf(node);
            MLInfo info = infos[idx];
            dump.dbg.write(info.line);
            dump.dbg.write(info.column);
        }
        if(dump.q.empty())
            break;
        node = dump.q.pop();
    }

    byte hdr[] = MAGIC_FILE_VARIANT('M');
    sk->Write(sk, hdr, sizeof(hdr));

    dump.vals.serialize(sk, sp);

    dump.tree.flush(sk);

    // TODO: make this conditional
    dump.dbg.flush(sk);
}
