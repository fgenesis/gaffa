#include "mlir.h"
#include "strings.h"

// statements have no associated type
bool mlirIsStmt(MLCmd cmd)
{
    if(cmd == ML_LIST)
        return true;
    if(cmd < _ML_OP_MAX)
        return false;

    switch(cmd)
    {
    case ML_NAMEDECL:
    case ML_DECL:
    case ML_ASSIGN:
    case ML_IFELSE:
    case ML_WHILE:
    case ML_FOR:
    case ML_RETURN:
    case ML_EMIT:
    case ML_EXPORT:
    case ML_BLOCK:
    case ML_ITERDECL:
    case ML_ITERDECLVARIADIC:
    case ML_BREAK:
    case ML_CONTINUE:
    case ML_SINK:  // not a stmt, but has no value either
        return true;
    default: ;
    }
    return false;
}

size_t mlirNumParams(MLCmd cmd)
{
    switch(cmd)
    {
        case ML_CONST:
        case ML_VAR:
        case ML_EXT:
        case _ML_UPVAL:
        case _ML_LOCAL:
        case ML_DECL:
        case ML_FUNC:
        case ML_NEW_TABLE:
        case _ML_FUNCIDX:
        case ML_UNWRAPBIND:
            return 1;

        case ML_NAMEDECL:
        case ML_ITERDECL:
        case ML_ITERDECLVARIADIC:
            return 2;

        default: ;
    }

    return 0;
}

size_t mlirNumChildren(MLCmd cmd)
{
    if(cmd < _ML_OP_MAX)
        return GetOperatorArity((OperatorId)cmd);

    switch(cmd)
    {
        case ML_CONST:
        case ML_VAR:
        case _ML_UPVAL:
        case _ML_LOCAL:
        case ML_EXT:
        case _ML_VAL:
        case _ML_FUNCIDX:
        case _ML_ERROR:
        case _ML_EMPTY:
        case ML_BREAK:
        case ML_CONTINUE:
        case ML_VARARGS:
        case ML_VARARGCOUNT:
            return 0;

        case ML_RETURN:
        case ML_EMIT:
        case ML_ITERPACK:
        case ML_NEW_ARRAY:
        case ML_NEW_TABLE:
        case ML_EXPORT:
        case ML_SINK:
        case ML_BLOCK:
        case ML_IMPORT:
        case ML_COMPTIME:
        case ML_OPTIONAL:
        case ML_UNWRAPBIND:
        case ML_VALBLOCK:
        case ML_ITERDECLVARIADIC:
            return 1;

        case ML_NAMEDECL:
        case ML_DECL:
        case ML_ASSIGN:
        case ML_WHILE:
        case ML_FOR:
        case ML_GETNS:
        case ML_CALLADJ:
        case _ML_DISPATCH:
            return 2;

        case ML_IFELSE:
        case ML_MTHCALL:
        case ML_FUNC:
        case ML_ITERDECL:
        case ML_RANGE:
        case ML_GETINDEX:
        case ML_SETINDEX:
            return 3;

        case ML_LIST:
            assert(false && "use MLNode::numchildren()");
        default: ;
    }

    assert(false);
    return 0;
}

MLNode* MLNode::firstChild()
{
    assert(m.cmd != _ML_VAL);
    return m.chOffs ? this + m.chOffs : NULL;
}

MLSub MLNode::aslist()
{
    MLSub ret;
    if(m.cmd == ML_LIST)
    {
        ret.ch = firstChild();
        ret.n = list.len;
    }
    else
    {
        ret.ch = this;
        ret.n = 1;
    }
    return ret;
}

void MLNode::makedummy()
{
    m.cmd = ML_LIST;
    list.len = 0;
}

const MLNode* MLNode::firstChild() const
{
    assert(m.cmd != _ML_VAL);
    return m.chOffs ? this + m.chOffs : NULL;
}

Val MLNode::asVal() const
{
    STATIC_ASSERT(STATIC_OFFSETOF(MLNode, m.cmd) >= STATIC_END_OF(MLNode, val.type));

    assert(isconst());
    return val;
}

void MLNode::setVal(const ValU& v)
{
    val = v;
    m.cmd = _ML_VAL; // Write this later in case the compiler decides to copy .val plus padding area
    m.flags = 0; // known values never need a runtime check
}

bool MLNode::isconst() const
{
    assert(m.cmd != ML_CONST); // This should not be present when loaded
    return m.cmd == _ML_VAL;
}

void MLNode::setError(sref s)
{
    m.cmd = _ML_ERROR;
    m.p[0] = s;
    m.p[1] = 0;
    m.flags = 0;
}

void MLNode::setException(sref err, sref what)
{
    setError(err);
    m.p[1] = what;
}

void MLNode::setError(StringPool& sp, const char* err)
{
    setError(sp.put(err).id);
}

size_t MLNode::numchildren() const
{
    return m.cmd != ML_LIST ? mlirNumChildren((MLCmd)m.cmd) : list.len;
}

Type MLNode::type() const
{
    MLCmd cmd = (MLCmd)m.cmd;
    assert(cmd != ML_CONST);

    if(cmd == _ML_VAL)
        return val.type;

    if(mlirIsStmt(cmd))
        return PRIMTYPE_NOTYPE;

    return x.exprtype;

}
// ------------------------------------------------------------

MLIR::MLIR(GC& gc)
    : gc(gc)
{
}

MLIR::~MLIR()
{
    nodes.dealloc(gc);
    infos.dealloc(gc);
    vars.dealloc(gc);
    externals.dealloc(gc);
    funcs.dealloc(gc);
    symToVarRemap.dealloc(gc);
}

size_t MLIR::indexOf(const MLNode* node) const
{
    assert(node);
    const MLNode *base = nodes.data();
    assert(base <= node && node < base + nodes.size());
    return node - base;
}

size_t MLIR::indexOf(const MLVar* v) const
{
    size_t offs = v - vars.data();
    assert(offs < vars.size());
    return offs;
}

const MLInfo * MLIR::infoOf(const MLNode * node) const
{
    size_t idx = indexOf(node);
    return idx < infos.size() ? &infos[idx] : NULL;
}

MLVar* MLIR::getVarFromSymid(size_t symid)
{
    size_t idx = symToVarRemap[symid];
    return &vars[idx];
}

struct MLVisitFrame
{
    u32 node, parent;
    u32 firstChild, nch, next; // children, read once after pre() ran; next = next child to enter
    uintptr_t aux; // from pre(), for post()
};

// Depth-first with an explicit stack instead of recursion: long operator chains make very deep trees.
// Careful: Visiting may:
// 1) reallocate nodes[] -> don't keep pointers
// 2) Morph nodes into something else -> a node's children are read once, after its pre() ran
void MLIR::visit(MLVisitorPre pre, MLVisitorPost post, void *ud)
{
    PodArray<MLVisitFrame> stack;
    u32 nodeidx = 0, parentidx = 0; // the root is its own parent
    for(;;)
    {
        MLPreVisitResult vis = { VISIT_CONTINUE, 0 };
        if(pre)
            vis = pre(&nodes[nodeidx], &nodes[parentidx], ud);

        const MLNode *node = &nodes[nodeidx];
        const u32 nch = vis.res == VISIT_NOREC ? 0 : (u32)node->numchildren();
        const MLVisitFrame f = { nodeidx, parentidx, nch ? u32(nodeidx + node->m.chOffs) : 0, nch, 0, vis.aux };
        MLVisitFrame *pf = stack.push_back(gc, f);
        assert(pf); // TODO: handle alloc fail
        (void)pf;

        // Go to the next child of the innermost unfinished node, finishing nodes along the way
        for(;;)
        {
            MLVisitFrame& top = stack.back();
            if(top.next < top.nch)
            {
                parentidx = top.node;
                nodeidx = top.firstChild + top.next;
                ++top.next;
                break;
            }
            const MLVisitFrame done = stack.pop_back();
            if(post)
                post(&nodes[done.node], &nodes[done.parent], ud, done.aux);
            if(stack.empty())
            {
                stack.dealloc(gc);
                return;
            }
        }
    }
}

void MLNode::invalidate()
{
    m.cmd = _ML_DEAD;
}

bool mlOpensBlock(const MLNode *node, const MLNode *parent)
{
    if(node == parent) // the root
        return true;
    switch((MLCmd)node->m.cmd)
    {
        case ML_BLOCK:
        case ML_FUNC: // params + body
        case ML_FOR:  // iterators + body
        case ML_VALBLOCK:
            return true;
        default: ;
    }
    const MLNode *ch = parent->firstChild();
    switch((MLCmd)parent->m.cmd)
    {
        case ML_IFELSE: return node == ch + 1 || node == ch + 2; // each branch is its own block
        case ML_WHILE:  return node == ch + 1;
        default: ;
    }
    return false;
}
