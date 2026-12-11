#include "symtable.h"
#include "gaobj.h"
#include "gc.h"


SymTable::SymTable()
    : tab(PRIMTYPE_ANY, PRIMTYPE_ANY), next(NULL)
{
}

SymTable::~SymTable()
{
}

void SymTable::dealloc(GC& gc)
{
    tab.dealloc(gc);
}

SymTable* SymTable::GCNew(GC& gc)
{
    void *pa = gc_new(gc, sizeof(SymTable), PRIMTYPE_SYMTAB);
    if(!pa)
        return NULL;

    return GA_PLACEMENT_NEW(pa) SymTable;
}


void SymTable::addToNamespace(GC& gc, Type ns, sref key, const Val& val)
{
    ns &= ~TYPEBIT_CONST; // T and const T share methods
    // Important: Table uses nil and xnil to denote free/unused/tombstone keys.
    // Conveniently, sref is always a valid string, and is never 0, so this can never be nil/xnil.
    static_assert(PRIMTYPE_NIL == 0, "fail");
    assert(key && ns);

    // With this property established, we can mis-use a Val key to store 2 integers instead of a regular "Val".

    ValU k;
    k.type = (PrimType)key; // dirty cast, to make the compiler shut up
    k.u.opaque = ns;

    // Lastly: Make VERY sure the GC never sees our internal table directly!
    // When trying to interpret keys as values, it's likely to crash.
    tab.set(gc, k, val);
}

const Val* SymTable::lookupInNamespace(Type ns, sref key) const
{
    ns &= ~TYPEBIT_CONST; // T and const T share methods
    assert(key && ns);
    ValU k;
    k.type = (PrimType)key;
    k.u.opaque = ns;
    const Val *v = tab.getp(k);
    return v ? v : (next ? next->lookupInNamespace(ns, key) : NULL);
}

void SymTable::importFrom(GC& gc, const SymTable& o)
{
    const tsize n = o.tab.size();
    for(tsize i = 0; i < n; ++i)
    {
        const Val k = o.tab.keyat(i); // not a real Val, see addToNamespace(); only passed through
        Val v = o.tab.values().dynamicLookup(i);
        if(const Val *have = tab.getp(k))
            if(have->type != v.type || have->u.opaque != v.u.opaque)
                v = _Notype();
        tab.set(gc, k, v);
    }
}

void SymTable::visitNamespaced(sref key, NamespaceVisitor f, void *ud) const
{
    const tsize n = tab.size();
    for(tsize i = 0; i < n; ++i)
    {
        const Val k = tab.keyat(i); // not a real Val, see addToNamespace()
        const Type ns = (Type)k.u.opaque;
        if((sref)k.type == key && ns != PRIMTYPE_NORETURN) // NORETURN: plain symbols, see addSymbol()
            f(ud, ns, tab.values().dynamicLookup(i));
    }
}

const Val *SymTable::lookupObjectMethod(const GCobj* obj, sref methodname)
{
    Type t = obj->dtype->tid;
    return lookupInNamespace(t, methodname);
}


void SymTable::addSymbol(GC& gc, sref key, const Val& val)
{
    addToNamespace(gc, PRIMTYPE_NORETURN, key, val);
}

const Val* SymTable::lookupSymbol(sref key) const
{
    return lookupInNamespace(PRIMTYPE_NORETURN, key);
}
