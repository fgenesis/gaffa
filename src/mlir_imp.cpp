#include "mlir.h"
#include "hlir.h"
#include "symstore.h"
#include "runtime.h"

// This is put on any external symToVarRemap[] so that referencing an external symbol accentidally
// even though a local is intended it WILL cause an assert to fail
enum { EXTERNAL_BIT = 1 << 31 };

// does not reallocate nodes[]
void MLIR::_cons(Queue<Cons>& q, MLNode *dst, const HLNode *hl, unsigned flags)
{
    dst->m.chOffs = 0;
    if(hl)
    {
        dst->m.cmd = 0xff; // For debugging: Mark as queued
        Cons next { hl, indexOf(dst), flags };
        q.push(gc, next);
    }
    else
        dst->makedummy();
}

static void makeEmpty(MLNode *node)
{
    node->m.cmd = _ML_EMPTY;
    node->m.chOffs = 0;
    node->x.exprtype = PRIMTYPE_AUTO;
}

// '_' or '___' with an optional type
void MLIR::_sink(Queue<Cons>& q, MLNode *& dst, const HLNode *sink, const HLNode *type)
{
    assert(sink->type == HLNODE_SINK);
    MLCh s = _setupCh(dst, ML_SINK);
    dst->m.p[0] = sink->tok == Lexer::TOK_WSINK;
    MLNode *te = &nodes[s.chIdx];
    if(type)
        _cons(q, te, type);
    else
        makeEmpty(te);
}

// Returns the var index of the first declared var. The vars are consecutive; sinks have no var.
u32 MLIR::_decllist(Queue<Cons>& q, MLNode *& dst, const HLNode* decllist, const StringPool& sp)
{
    if(!decllist || !decllist->numchildren())
    {
        dst->makedummy();
        return 0;
    }
    const HLNode * const *dch = decllist->children();
    const size_t dstidx = indexOf(dst);

    MLCh s = _setupList(dst, decllist->numchildren());
    assert(s.n);

    u32 firstvar = 0;
    u32 nvars = 0;

    printf("MLIR::_decllist size %u\n", (unsigned)s.n);
    for(size_t i = 0; i < s.n; ++i)
    {
        const HLVarDef *vd = dch[i]->as<HLVarDef>();
        MLNode *ch = &nodes[s.chIdx + i]; // _sink() may reallocate
        if(dch[i]->flags & HLFLAG_VARIADIC) // '...' ends a parameter list; the variadic params have no var
        {
            assert(i + 1 == s.n);
            MLCh vs = _setupCh(ch, ML_SINK);
            ch->m.p[0] = ML_SINK_VARIADIC;
            MLNode *te = &nodes[vs.chIdx];
            if(vd->type) // 'T...' on an identifier only marks the param; the type is T
                _cons(q, te, vd->type);
            else
                makeEmpty(te);
            continue;
        }
        if(vd->ident->type == HLNODE_SINK)
        {
            _sink(q, ch, vd->ident, vd->type);
            continue;
        }

        const HLIdent *id = vd->ident->as<HLIdent>();
        const char *name = sp.lookup(id->nameStrId).s;
        printf("ML decl %u '%s', symid %u, strid %u\n", (unsigned)i, name, id->symid, id->nameStrId);

        // Symbols are declared in a row. Their symids may have externals in between
        // (eg. type names first used in the list), but those don't get vars.
        const u32 varidx = symToVarRemap[id->symid];
        assert(!(varidx & EXTERNAL_BIT));
        if(!nvars)
            firstvar = varidx;
        assert(varidx == firstvar + nvars);
        ++nvars;

        if(vd->type)
            _cons(q, ch, vd->type);
        else if(dch[i]->flags & IDENTFLAGS_OPTIONALTYPE) // var?: deduced, then made optional
        {
            MLCh os = _setupCh(ch, ML_OPTIONAL); // may reallocate nodes[]
            makeEmpty(&nodes[os.chIdx]);
        }
        else
            makeEmpty(ch); // type deduced from the value
    }

    dst = &nodes[dstidx];
    return firstvar;
}

// '_' params have no var, but would need a slot (TODO). Variadic params ('uint ...') are fine.
static bool allParamsNamed(const HLNode *decllist)
{
    const size_t n = decllist ? decllist->numchildren() : 0;
    const HLNode * const *dch = n ? decllist->children() : NULL;
    for(size_t i = 0; i < n; ++i)
    {
        if(dch[i]->flags & HLFLAG_VARIADIC)
            continue;
        const HLNode *id = dch[i]->as<HLVarDef>()->ident;
        if(!id || id->type != HLNODE_IDENT)
            return false;
    }
    return true;
}

MLIR::MLCh MLIR::_setupChDefault(Queue<Cons>& q, MLNode* node, const HLNode* hl, MLCmd cmd)
{
    const HLAssignment& a = hl->u.assignment;
    const MLCh s = _setupCh(node, cmd);
    MLNode *ch = &nodes[s.chIdx];
    const size_t N = hl->numchildren();
    assert(N <= s.n);
    const HLNode * const * hlch = hl->children();
    for(size_t i = 0; i < N; ++i)
        _cons(q, &ch[i], hlch[i]);
    return s;
}

void MLIR::_opr(Queue<Cons>& q, MLNode *& dst, OperatorId op, const HLNode *hl)
{
    assert(op != OP_ERROR && op < _OP_MAX);
    MLCh s = _setupCh(dst, (MLCmd)op);
    assert(s.n == GetOperatorArity(op));
    assert(s.n == hl->numchildren());
    const HLNode * const *hlch = hl->children();
    MLNode *ch = &nodes[s.chIdx];
    for(size_t i = 0; i < s.n; ++i)
        _cons(q, &ch[i], hlch[i]);
}

// Don't call this recursively, call _cons() instead
void MLIR::_construct(Queue<Cons>& q, MLNode *dst, const HLNode *hl, unsigned flags, StringPool& sp)
{
    const HLNodeType hltype = (HLNodeType)hl->type;

    switch(hltype)
    {
        case HLNODE_BLOCK: // A scope. Its stmts go into a list, so a single stmt keeps its block.
        {
            if(flags & CONS_BODY) // The parent opens a block anyway, see mlOpensBlock()
                goto dolist;
            MLCh s = _setupCh(dst, ML_BLOCK);
            assert(s.n == 1);
            dst = &nodes[s.chIdx];
            goto dolist;
        }

        case HLNODE_LIST:
        case HLNODE_ITER_DECLLIST: // the iterators of a for loop
        {
dolist:
            const MLCh s = _setupList(dst, hl->numchildren()); // add all children
            const HLNode * const *hlch = hl->children();
            MLNode *ch = &nodes[s.chIdx];
            const unsigned chflags = hltype == HLNODE_ITER_DECLLIST ? CONS_ITERDECL : 0;
            for(size_t i = 0; i < s.n; ++i)
                _cons(q, &ch[i], hlch[i], chflags);
            return;
        }

        case HLNODE_CONSTANT_VALUE:
            dst->setVal(hl->u.constant.val);
            return;

        case HLNODE_IDENT:
            if((hl->flags & IDENTFLAGS_OPTIONALTYPE) && !(flags & CONS_NOTYPEMOD)) // T?
            {
                MLCh s = _setupCh(dst, ML_OPTIONAL);
                assert(s.n == 1);
                _cons(q, &nodes[s.chIdx], hl, CONS_NOTYPEMOD);
                return;
            }
            dst->tmp.hlnode = hl;
            dst->m.cmd = _ML_UVAR; // To be resolved later
            return;

        case HLNODE_NAME:
            dst->setVal(Val(_Str(hl->u.name.nameStrId)));
            return;

        case HLNODE_VARDECLASSIGN:
        {
            const bool iter = flags & CONS_ITERDECL;
            const HLNode *vals = hl->u.vardecllist.vallist;
            const bool itervar = iter && vals->numchildren() == 1 && vals->children()[0]->type == HLNODE_VARARGS; // x = ...
            MLCh s = _setupCh(dst, !iter ? ML_DECL : itervar ? ML_ITERDECLVARIADIC : ML_ITERDECL);
            assert(s.n == (!iter ? 2u : itervar ? 1u : 3u));

            const HLNode *decls = hl->u.vardecllist.decllist;
            MLNode *ch = &nodes[s.chIdx];
            const size_t idx = indexOf(dst);
            const u32 firstvar = _decllist(q, ch, decls, sp); // may reallocate nodes[]
            nodes[idx].m.p[0] = firstvar;
            if(itervar) // nothing else; the hidden vars are allocated while folding
            {
                nodes[idx].m.p[1] = ML_ITER_NOHIDDEN;
                return;
            }

            // Continue expanding RHS expressions
            if(!iter)
            {
                _cons(q, &ch[1], vals);
                return;
            }

            // An iterator: a single iterator expr. The hidden vars are allocated while folding.
            assert(vals->numchildren() == 1);
            nodes[idx].m.p[1] = ML_ITER_NOHIDDEN;
            _cons(q, &ch[1], vals->children()[0]);
            makeEmpty(&ch[2]); // the iteration method, found while folding
            return;
        }

        case HLNODE_FORLOOP:
        {
            const HLForLoop& f = hl->u.forloop;
            MLCh s = _setupCh(dst, ML_FOR);
            assert(s.n == 2);
            MLNode *ch = &nodes[s.chIdx];
            _cons(q, &ch[0], f.iter); // HLNODE_ITER_DECLLIST
            _cons(q, &ch[1], f.body, CONS_BODY);
            return;
        }

        case HLNODE_RANGE: // only as an iterator expr
        {
            const HLRange& r = hl->u.range;
            MLCh s = _setupCh(dst, ML_RANGE);
            assert(s.n == 3);
            MLNode *ch = &nodes[s.chIdx];
            const HLNode * const parts[] = { r.begin, r.end, r.step };
            for(size_t i = 0; i < 3; ++i)
            {
                if(parts[i])
                    _cons(q, &ch[i], parts[i]);
                else
                    makeEmpty(&ch[i]);
            }
            return;
        }

        case HLNODE_BREAK:
        case HLNODE_CONTINUE:
            dst->m.cmd = hltype == HLNODE_BREAK ? ML_BREAK : ML_CONTINUE;
            dst->m.chOffs = 0;
            return;

        case HLNODE_FUNCDECL:
        {
            const HLFuncDecl& decl = hl->u.funcdecl;
            if(decl.namespac) // namespaced names are not symbols, just names; they get a hidden var
            {
                const sref name = decl.ident->as<HLName>()->nameStrId;
                const u32 varidx = (u32)vars.size();
                MLVar *v = vars.alloc_n(gc, 1);
                v->name = name;
                v->kind = MLVar::CVAR;
                v->known.type = PRIMTYPE_NOTYPE;
                dst->m.p[0] = name;
                dst->m.p[1] = varidx;
            }
            else
            {
                const HLIdent *hname = decl.ident->as<HLIdent>();
                dst->m.p[0] = hname->nameStrId;
                dst->m.p[1] = hname->symid;
            }

            MLCh s = _setupCh(dst, ML_NAMEDECL);
            assert(s.n == 2);
            MLNode *ch = &nodes[s.chIdx];

            _cons(q, &ch[0], decl.namespac);
            _cons(q, &ch[1], decl.value);
            return;
        }

        case HLNODE_FUNCTION:
        {
            const HLFunction& f = hl->u.func;
            const HLFunctionHdr *fh = f.hdr->as<HLFunctionHdr>();
            if(!allParamsNamed(fh->paramlist))
            {
                dst->setError(sp, "'_' parameters not implemented yet in MLIR");
                return;
            }

            MLCh s = _setupCh(dst, ML_FUNC);
            assert(s.n == 3);
            MLNode *ch = &nodes[s.chIdx];

            unsigned ff = 0;
            const size_t idx = indexOf(dst);
            if(f.hdr->flags & FUNCFLAGS_CONST)
                ff |= MLFUNC_CONST;
            if(f.hdr->flags & FUNCFLAGS_PURE)
                ff |= MLFUNC_PURE;
            dst->m.flags = (byte)ff;
            const u32 firstvar = _decllist(q, ch, fh->paramlist, sp); // may reallocate nodes[]
            nodes[idx].m.p[0] = firstvar;

            // Return types: a trailing 'T...' or '...' (any...) becomes a variadic sink, like variadic params
            const HLNode *rets = fh->rettypes;
            const size_t nr = rets ? rets->numchildren() : 0;
            const HLNode *lastr = nr ? rets->children()[nr - 1] : NULL;
            if(!lastr || !(lastr->flags & HLFLAG_VARIADIC))
                _cons(q, &ch[1], rets);
            else
            {
                MLNode *rl = &ch[1];
                const MLCh ls = _setupList(rl, nr); // may reallocate nodes[]
                for(size_t i = 0; i + 1 < nr; ++i)
                    _cons(q, &nodes[ls.chIdx + i], rets->children()[i]);
                MLNode *vs = &nodes[ls.chIdx + nr - 1];
                const MLCh sc = _setupCh(vs, ML_SINK); // may reallocate nodes[]
                vs->m.p[0] = ML_SINK_VARIADIC;
                MLNode *te = &nodes[sc.chIdx];
                if(lastr->type == HLNODE_IDENT) // 'T...' (the '...' on the identifier is otherwise ignored)
                    _cons(q, te, lastr);
                else
                    makeEmpty(te); // '...'
            }
            ch = &nodes[s.chIdx];
            _cons(q, &ch[2], f.body, CONS_BODY);
            return;
        }

        case HLNODE_CONDITIONAL:
        {
            const HLConditional& c = hl->u.conditional;
            MLCh s = _setupCh(dst, ML_IFELSE);
            assert(s.n == 3);
            MLNode *ch = &nodes[s.chIdx];
            _cons(q, &ch[0], c.condition);
            _cons(q, &ch[1], c.ifblock, CONS_BODY);
            _cons(q, &ch[2], c.elseblock, CONS_BODY); // no else: empty list
            return;
        }

        case HLNODE_UNWRAPBIND: // if(x => v)
        {
            const HLUnwrapBind& ub = hl->u.unwrapbind;
            const u32 symid = ub.ident->as<HLIdent>()->symid;
            const u32 varidx = symToVarRemap[symid];
            assert(!(varidx & EXTERNAL_BIT));
            MLCh s = _setupCh(dst, ML_UNWRAPBIND);
            assert(s.n == 1);
            dst->m.p[0] = varidx;
            _cons(q, &nodes[s.chIdx], ub.val);
            return;
        }

        case HLNODE_WHILELOOP:
        {
            const HLWhileLoop& w = hl->u.whileloop;
            MLCh s = _setupCh(dst, ML_WHILE);
            assert(s.n == 2);
            MLNode *ch = &nodes[s.chIdx];
            _cons(q, &ch[0], w.cond);
            _cons(q, &ch[1], w.body, CONS_BODY);
            return;
        }

        case HLNODE_VALBLOCK: // $stmt
        {
            MLCh s = _setupCh(dst, ML_VALBLOCK);
            assert(s.n == 1);
            _cons(q, &nodes[s.chIdx], hl->u.valblock.body, CONS_BODY);
            return;
        }

        case HLNODE_COMPTIME:
            _setupChDefault(q, dst, hl, hl->tok == Lexer::TOK_IMPORT ? ML_IMPORT : ML_COMPTIME);
            return;

        case HLNODE_RETURNEMIT:
        {
            const HLReturnEmit& ry = hl->u.retn;
            MLCmd cmd;
            switch(hl->tok)
            {
                case Lexer::TOK_RETURN: cmd = ML_RETURN; break;
                case Lexer::TOK_EMIT: cmd = ML_EMIT; break;
                default: unreachable();
            }
            MLCh s = _setupCh(dst, cmd);
            assert(s.n == 1);
            MLNode *ch = &nodes[s.chIdx];
            _cons(q, &ch[0], ry.what);
            return;
        }

        case HLNODE_UNARY:
            if(hl->u.unary.opid == OP_ULEN && hl->u.unary.a && hl->u.unary.a->type == HLNODE_VARARGS) // #...
            {
                dst->m.cmd = ML_VARARGCOUNT;
                dst->m.chOffs = 0;
                return;
            }
            _opr(q, dst, hl->u.unary.opid, hl);
            return;

        case HLNODE_VARARGS: // ...
            dst->m.cmd = ML_VARARGS;
            dst->m.chOffs = 0;
            return;

        case HLNODE_BINARY:
            _opr(q, dst, hl->u.binary.opid, hl);
            return;

        case HLNODE_ARRAYCONS:
        {
            MLCh s = _setupCh(dst, ML_NEW_ARRAY);
            assert(s.n == 1);
            dst = &nodes[s.chIdx];
            goto dolist;
        }

        case HLNODE_TABLECONS:
        {
            MLCh s = _setupCh(dst, ML_NEW_TABLE);
            assert(s.n == 1);

            const HLNode * const *hlch = hl->children();
            const size_t nch = hl->numchildren();
            assert(nch % 2 == 0);
            size_t numkv = 0;
            for(size_t i = 0; i < nch; i += 2)
                numkv += !!hlch[i];
            dst->m.p[0] = numkv; // For parsing: This many entries are pairs, the rest is just values
            const size_t onlyv = (nch - numkv * 2) / 2;

            MLNode *ch = &nodes[s.chIdx];
            MLCh ls = _setupList(ch, numkv * 2 + onlyv);
            ch = &nodes[ls.chIdx]; // This now points to the list elements

            // Key+value goes first...
            MLNode *kv = ch;
            for(size_t i = 0; i < nch; i += 2)
                if(const HLNode *hk = hlch[i])
                {
                    assert(hlch[i+1]);
                    if(hk->type == HLNODE_NAME) // Ensure that names are really just literal strings, ie. {k=v} becomes {["k"]=v}
                        kv[0].setVal(Val(_Str(hk->u.name.nameStrId)));
                    else
                        _cons(q, &kv[0], hk);
                    _cons(q, &kv[1], hlch[i+1]);
                    kv += 2;
                }

            // ... afterwards just values
            MLNode *a = &ch[numkv * 2];
            for(size_t i = 0; i < nch; i += 2)
                if(!hlch[i])
                    _cons(q, a++, hlch[i+1]);

            assert(a == &ch[ls.n]); // Ensure we got exactly as many children as expected
            return;

        }

        case HLNODE_ASSIGNMENT:
        {
            const HLNode *dsts = hl->u.assignment.dstlist;
            const size_t n = dsts->numchildren();
            for(size_t i = 0; i < n; ++i)
            {
                const HLNodeType t = (HLNodeType)dsts->children()[i]->type;
                if(t != HLNODE_IDENT && t != HLNODE_SINK && t != HLNODE_INDEXASSIGN)
                {
                    dst->setError(sp, "Assigning to namespaces is not implemented yet in MLIR");
                    return;
                }
            }
            _setupChDefault(q, dst, hl, ML_ASSIGN);
            return;
        }

        case HLNODE_SINK: // assignment target
            _sink(q, dst, hl, NULL);
            return;

        case HLNODE_CALL:
            _setupChDefault(q, dst, hl, (MLCmd)OP_CALL);
            return;

        case HLNODE_MTHCALL:
            _setupChDefault(q, dst, hl, ML_MTHCALL);
            return;

        case HLNODE_INDEX:
        case HLNODE_INDEXASSIGN: // an assignment target (the parser makes it from a HLNODE_INDEX)
        {
            const MLCh s = _setupChDefault(q, dst, hl, hltype == HLNODE_INDEX ? ML_GETINDEX : ML_SETINDEX);
            assert(s.n == 3);
            makeEmpty(&nodes[s.chIdx + 2]); // the function to call, found while folding
            return;
        }

        case HLNODE_NS_INDEX:
            _setupChDefault(q, dst, hl, ML_GETNS);
            return;

        case HLNODE_CALLADJ:
            _setupChDefault(q, dst, hl, ML_CALLADJ);
            return;


        case HLNODE_FUNCTIONHDR: // handled as part of HLNODE_FUNCTION
            assert(false);
            break;

        // not adding a default label here to keep compiler warnings
    }

    char buf[64];
    snprintf(buf, sizeof(buf), "HLIR node type %u not implemented yet in MLIR", hltype);
    dst->setError(sp, buf);
}

void MLIR::construct(const HLNode* root, Symstore& syms, StringPool& sp, Options options)
{
    _setupVars(syms, sp);

    Queue<Cons> q;
    PodArray<size_t> unresolved; // index of each node to fix
    unresolved.reserve(gc, syms.knownSize());

    Cons r { root, indexOf(_add(1)), CONS_BODY }; // the root opens a block
    for(;;)
    {
        _construct(q, &nodes[r.mlidx], r.hl, r.flags, sp); // This may reallocate nodes[], don't keep a pointer

        if(!(options & STRIP_DEBUGINFO))
        {
            if(infos.size() < nodes.size())
            {
                const size_t n = nodes.size() - infos.size();
                MLInfo *ni = infos.alloc_n(gc, n);
                memset(ni, 0, n * sizeof(MLInfo)); // not all nodes come from a HLNode
            }

            MLInfo &info = infos[r.mlidx];
            info.line = r.hl->line;
            info.column = r.hl->column;
        }

        switch((MLCmd)nodes[r.mlidx].m.cmd)
        {
            case _ML_UVAR:
                unresolved.push_back(gc, r.mlidx);
                break;

            default: ;
        }

        if(q.empty())
            break;
        r = q.pop();
    }

    q.dealloc(gc);

    _resolveVars(unresolved.data(), unresolved.size(), syms);

    unresolved.dealloc(gc);
}

// Note: This could be split up into a function that does the vars and a postproc step
// instead of pushing into unresolved vec (above). Would remove an allocation.
void MLIR::_setupVars(Symstore& syms, StringPool& sp)
{
    const size_t nsyms = syms.knownSize();
    vars.reserve(gc, nsyms); // Need at least this many; maybe some more for upvalues

    symToVarRemap.resize(gc, nsyms);

    // Setup all symbols
    for(size_t symid = 0; symid < nsyms; ++symid)
    {
        // This inits only the fields that are serialized; the rest stays uninited for now until folding
        const Symstore::Sym *sym = syms.getsym(symid);
        bool mut = sym->referencedHow & SYMREF_MUTABLE;

        if(sym->referencedHow & SYMREF_EXTERNAL)
        {
            assert(!mut);
            assert(!(sym->usage & SYMUSE_UPVAL));

            u32 extid = (u32)externals.size();
            symToVarRemap[symid] = extid | EXTERNAL_BIT;

            MLExternal *e = externals.alloc_n(gc, 1);
            e->name = sym->nameStrId;

            printf("EXT[%u]: %s @ symidx %u\n",
                extid, sp.lookup(e->name).s, (unsigned)symid);
        }
        else
        {
            symToVarRemap[symid] = (u32)vars.size();

            MLVar *v = vars.alloc_n(gc, 1);

            v->name = sym->nameStrId;
            v->kind = mut ? MLVar::MUTVAR : MLVar::CVAR;
            v->known.type = PRIMTYPE_NOTYPE;

            printf("VAR[%u]: %s [kind %u] @ symidx %u\n",
                symToVarRemap[symid], sp.lookup(v->name).s, v->kind, (unsigned)symid);
        }
    }
}

void MLIR::_resolveVars(const size_t *unresolved, size_t N, Symstore& syms)
{
    printf("Resolve %u occurences\n", (unsigned)N);
    for(size_t i = 0; i < N; ++i)
    {
        MLNode *node = &nodes[unresolved[i]];

        switch((MLCmd)node->m.cmd)
        {
            case _ML_UVAR: // Resolve and decide whether it becomes a local or an external
            {
                // TODO: given EXTERNAL_BIT, can we get rid of storing the HLNode?
                const HLIdent *hlident = node->tmp.hlnode->as<HLIdent>();
                ScopeReferral referral = (ScopeReferral)hlident->ex.u.scoperef;
                assert(referral != SCOPEREF_NOREF);
                const Symstore::Sym *sym = syms.getsym(hlident->symid);

                node->m.cmd = (sym->referencedHow & SYMREF_EXTERNAL) ? ML_EXT : ML_VAR;
                u32 idx = symToVarRemap[hlident->symid]; // var idx or ext idx
                node->m.p[0] = idx & ~EXTERNAL_BIT;
                break;
            }

            default:
                unreachable();
        }
    }
}

typedef void (*ConvertFunc)(MLNode& m, HLNode& h);

void MLIR::convertVarDef(MLNode& m, HLNode& h)
{
    HLVarDef *def = h.as<HLVarDef>();
    //def->ident->as<HLIdent>()->
}

MLNode* MLIR::_add(size_t n)
{
    MLNode *p = n ? nodes.alloc_n(gc, n) : NULL;
    if(p)
        memset(p, 0, n * sizeof(*p)); // flags must start out clear
    return p;
}

MLIR::MLCh MLIR::_setupCh(MLNode *& node, MLCmd cmd)
{
    assert(cmd != ML_LIST);
    size_t idx = indexOf(node);
    size_t n = mlirNumChildren(cmd);
    MLNode *ch = _add(n); // may reallocate & invalidate node. TODO: handle alloc fail
    node = &nodes[idx]; // fix ptr
    node->m.chOffs = ch ? ch - node : 0;
    node->m.cmd = cmd;

    for(size_t i = 0; i < n; ++i) // For debugging
        ch[i].m.cmd = 0xfc;

    MLCh ret;
    ret.n = n;
    ret.chIdx = indexOf(ch);
    return ret;
}

MLIR::MLCh MLIR::_setupList(MLNode *& node, size_t n)
{
    // There are no lists of length 1 -> re-use already existing node as the one list child.
    // This is just an optimizaton and the code should be correct with or without this shortcut.
    MLNode *ch;
    if(n != 1)
    {
        size_t idx = indexOf(node);
        ch = _add(n); // may reallocate & invalidate node. TODO: handle alloc fail
        node = &nodes[idx]; // fix ptr
        node->m.cmd = ML_LIST;
        node->list.len = n;
        node->m.chOffs = ch ? ch - node : 0;
    }
    else
    {
        ch = node;
    }

    for(size_t i = 0; i < n; ++i)
        ch[i].m.cmd = 0xf1;

    MLCh ret;
    ret.n = n;
    ret.chIdx = ch ? indexOf(ch) : 0;
    return ret;
}

size_t MLIR::addChildren(size_t nodeidx, MLCmd cmd, size_t n)
{
    const size_t oldsize = nodes.size();
    MLNode *node = &nodes[nodeidx];
    const MLCh ch = cmd == ML_LIST ? _setupList(node, n) : _setupCh(node, cmd);
    if(infos.size() == oldsize) // new nodes get the debug info of their parent
    {
        const MLInfo info = infos[nodeidx];
        for(size_t i = oldsize; i < nodes.size(); ++i)
            infos.push_back(gc, info); // TODO: handle alloc fail
    }
    return ch.chIdx;
}
