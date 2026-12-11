#pragma once

#include "symtable.h"
#include "strings.h"
#include "typing.h"


void rtinit(SymTable& syms, GC& gc, StringPool& sp, TypeRegistry& tr);

class Table;
struct DFunc;

// Method dispatch by the runtime type of self, for calling a method of 'any' (see _ML_DISPATCH in mlir.h):
// tab is a Table(type, func) built by the compiler. Looks up self's exact type, then, for a specialized
// Array(T) / Table(K, V), its type family (array, table). NULL if there's no method for self's type.
const DFunc *dispatchLookup(const TypeRegistry& tr, const Table& tab, const Val& self);
