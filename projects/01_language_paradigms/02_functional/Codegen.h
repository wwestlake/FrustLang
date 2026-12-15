#pragma once

// Deliberately small first pass: literals, binary ops (int-vs-float-correct,
// unlike the very first prototype this project had), identifiers, `let`,
// `return`, plain function calls, and function decls with real per-param/
// return types (including following type aliases). No effects, components,
// quote/unquote, structs, smart pointers, or casts yet - those come once
// this slice is proven out end-to-end through the JIT.
//
// There's no separate semantic-analysis pass yet either, so type
// consistency is handled here, ad hoc, by just looking at the LLVM types of
// already-codegen'd operands (codegen proceeds bottom-up, so by the time a
// BinaryExpr is compiled, both operands already exist as concrete
// llvm::Value*s to inspect) rather than via a real inference/checking pass.

#include "AST.h"
#include "Diagnostics.h"
#include "TypeCheck.h"

#include <map>

#include <llvm/IR/Constants.h>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Verifier.h>
#include <llvm/IR/Intrinsics.h>
#include <llvm/Support/raw_ostream.h>

#include <cstdlib>
#include <iostream>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace frust {

inline bool hasPerform(const Expr* expr) {
    if (!expr) return false;
    if (expr->kind == ExprKind::Perform) return true;
    if (hasPerform(expr->lhs)) return true;
    if (hasPerform(expr->rhs)) return true;
    if (hasPerform(expr->condExpr)) return true;
    if (hasPerform(expr->elseExpr)) return true;
    for (auto* s : expr->statements) if (hasPerform(s)) return true;
    for (auto* a : expr->args) if (hasPerform(a)) return true;
    for (auto& hc : expr->handleCases) if (hasPerform(hc.body)) return true;
    for (auto& arm : expr->matchArms) if (hasPerform(arm.body)) return true;
    return false;
}

class Codegen {
public:
    std::string currentNamespace;
    bool emitDebugTicks = false;
public:
    Codegen(llvm::LLVMContext& ctx, llvm::Module& mod)
        : context(ctx), module(mod), builder(ctx) {
        if (const char* env = std::getenv("FRUST_DEBUG_TICKS")) {
            emitDebugTicks = (env[0] == '1' || env[0] == 't' || env[0] == 'T');
        }
    }

    void setEmitDebugTicks(bool enabled) { emitDebugTicks = enabled; }

    // Pre-binds `name` to a constant f64 value before compiling - how the
    // REPL replays previously-`let`-bound variables into each new,
    // otherwise-fresh compile. See ReplSession's header comment for why
    // values are tracked as plain doubles rather than kept alive as live
    // JIT state across calls.
    void seedConstant(const std::string& name, double value) {
        namedValues[name] = llvm::ConstantFP::get(context, llvm::APFloat(value));
    }

    // Codegens every function/method decl with a body. Returns false if any
    // failed (a message was already printed to stderr).
    bool compileProgram(const Program& prog) {
        hadCodegenError = false;

        // Before anything is generated, make sure the program's basic types make sense (see TypeCheck.h). What does not
        // is reported here as an ordinary error; the code below then never meets an operator or call it cannot build.
        {
            TypeChecker checker;
            const bool sensible = checker.check(prog, [](const SourceLoc& loc, const std::string& message) {
                Diag() << "frust: codegen error: " << loc.line << ":" << loc.col << ": " << message << "\n";
            });
            if (!sensible) return false;
        }

        indexTypeAliases(prog);
        // Every enum and interface name is known before ANY field or payload type is resolved, so types may refer to
        // each other in any order - a struct field typed as an enum or an interface, an enum carrying an enum declared
        // after it, a type recursive through a struct (FRUST_LANG_SPEC.md "Declaration order"). Structs already do
        // the same in indexStructs.
        indexInterfaceDecls(prog);
        declareEnumNames(prog);
        indexStructs(prog); // must precede signature declaration below - param/return types can name a struct
        if (hadCodegenError) return false;
        indexEnums(prog); // same reason, plus synthesizes variant constructor decls into enumVariantConstructorDecls (below)
        if (hadCodegenError) return false;
        indexGenericImplTemplates(prog); // LANGUAGE_GAPS.md's generic-impl-methods work - see that function's own comment

        // Every ordinary decl PLUS the synthesized enum-variant-constructor
        // decls (indexEnums, just above) - folded into one list so the
        // passes below need no enum-specific special-casing at all; a
        // constructor is just another Function-kind decl to them. prog
        // itself is `const Program&`, so this can't be prog.decls directly
        // pushed into - a separate combined vector instead.
        std::vector<Decl*> allDecls(prog.decls.begin(), prog.decls.end());
        for (auto& d : enumVariantConstructorDecls) allDecls.push_back(d.get());

        // Synthesize print_f64
        llvm::Constant* formatStr = llvm::ConstantDataArray::getString(context, "%f\n");
        llvm::GlobalVariable* formatVar = new llvm::GlobalVariable(module, formatStr->getType(), true, llvm::GlobalValue::PrivateLinkage, formatStr, ".str.print_f64");
        llvm::FunctionType* printfType = llvm::FunctionType::get(llvm::Type::getInt32Ty(context), {llvm::PointerType::getUnqual(context)}, true);
        llvm::FunctionCallee printfFunc = module.getOrInsertFunction("printf", printfType);
        llvm::FunctionType* printF64Type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {llvm::Type::getDoubleTy(context)}, false);
        llvm::Function* printF64Func = llvm::Function::Create(printF64Type, llvm::Function::ExternalLinkage, "print_f64", module);
        llvm::BasicBlock* printBb = llvm::BasicBlock::Create(context, "entry", printF64Func);
        llvm::IRBuilder<> printBuilder(printBb);
        llvm::Value* formatPtr = printBuilder.CreatePointerCast(formatVar, llvm::PointerType::getUnqual(context));
        printBuilder.CreateCall(printfFunc, {formatPtr, printF64Func->getArg(0)});
        printBuilder.CreateRetVoid();

        indexEffectDecls(prog);
        if (!compileManifestDecl(prog)) return false;
        if (!compileNodeReflection(prog)) return false;

        // Generic free functions (LANGUAGE_GAPS.md #4's remaining piece) -
        // mirrors indexStructs' own generic-struct handling: a generic
        // function's bare name never gets a real signature declared
        // (there's no single real llvm::Function for "identity" alone,
        // only for a concrete instantiation like "identity<i64>") -
        // remember the template here, monomorphize lazily per concrete
        // call site instead (getOrCreateMonomorphizedFunction).
        for (auto* decl : allDecls) {
            const auto* function = functionFor(*decl);
            if (function && !function->genericParams.empty()) {
                genericFunctionTemplates[function->name] = function;
            }
        }

        // Pass 1: declare every (non-generic) function/method *signature*
        // up front, so calls resolve regardless of textual order -
        // module.getFunction() lookups (compileCall, method dispatch)
        // only succeed once a signature has been declared. Without this,
        // sibling methods in the same impl block calling each other
        // would be order-dependent.
        for (auto* decl : allDecls) {
            const auto* function = functionFor(*decl);
            if (function && function->genericParams.empty()) {
                declareFunctionSignature(*function);
            } else if (decl->kind == DeclKind::Impl && decl->implDecl->genericParams.empty()) {
                // A generic impl block's methods (LANGUAGE_GAPS.md's
                // generic-impl-methods work) are never declared under
                // their bare "BaseType::method" name - there's no single
                // real signature for it (a param/return typed `T` isn't a
                // real type until a concrete receiver supplies one).
                // indexGenericImplTemplates already remembered the
                // template; getOrCreateMonomorphizedMethod builds a real
                // signature lazily per concrete instantiation instead.
                for (auto* m : decl->implDecl->methods) declareFunctionSignature(*m);
            }
        }
        if (hadCodegenError) return false;

        // Vtables: needs every method's real llvm::Function to exist as a
        // DECLARATION (Pass 1, above) - a vtable slot just references that
        // Function's address, which is stable as soon as it's declared,
        // not only once its body is filled in. Has to run before Pass 2
        // (not after): a function body compiled in Pass 2 - e.g.
        // `let a: Automation = RampAutomation { ... }` inside `start_app`
        // - needs the vtable to already exist the moment it runs, and
        // Pass 2 compiles decls in file order with no guarantee an impl
        // block textually precedes every function that constructs an
        // interface value from it.
        bool ok = true;
        for (auto* decl : prog.decls) {
            if (decl->kind != DeclKind::Impl || decl->implDecl->interfaceName.empty()) continue;
            if (!buildVtable(*decl->implDecl)) ok = false;
        }

        // Pass 1.5: pre-monomorphize every explicit-generic-arg call site
        // (`identity::<i64>(x)`) found anywhere in a non-generic
        // function/method body, BEFORE Pass 2's regular bodies compile -
        // getOrCreateMonomorphizedFunction is deliberately not safe to
        // call reentrantly (compileFunction doesn't save/restore
        // namedValues or the builder's insert point, only its own
        // coroutine-context locals), so every instantiation needed by the
        // whole program has to exist before Pass 2 starts, not be
        // triggered lazily from inside it. A generic function's OWN body
        // calling another explicit-generic-arg function is a real,
        // named limitation this misses - not scanned (see
        // getOrCreateMonomorphizedFunction's own comment).
        {
            std::vector<std::pair<std::string, std::vector<std::string>>> genericCallSites;
            for (auto* decl : allDecls) {
                const auto* function = functionFor(*decl);
                if (function && function->genericParams.empty() && function->body) {
                    collectGenericCallSites(function->body, genericCallSites);
                } else if (decl->kind == DeclKind::Impl) {
                    for (auto* m : decl->implDecl->methods) {
                        if (m->body) collectGenericCallSites(m->body, genericCallSites);
                    }
                }
            }
            for (auto& site : genericCallSites) {
                if (!getOrCreateMonomorphizedFunction(site.first, site.second)) ok = false;
            }
        }

        // Pass 2: fill in (non-generic) bodies. Generic function templates
        // are never compiled under their own bare name - only their
        // monomorphized clones (Pass 1.5, above) are real functions.
        for (auto* decl : allDecls) {
            const auto* function = functionFor(*decl);
            if (function && function->genericParams.empty()
                && (function->body != nullptr || function->isExtern)) {
                if (!compileFunction(*function)) ok = false;
            } else if (decl->kind == DeclKind::Impl && decl->implDecl->genericParams.empty()) {
                for (auto* m : decl->implDecl->methods) {
                    if (!compileFunction(*m)) ok = false;
                }
            }
        }
        return ok && !hadCodegenError;
    }

private:
    static const FunctionDecl* functionFor(const Decl& decl) {
        if (decl.kind == DeclKind::Function) return decl.functionDecl;
        if (decl.kind == DeclKind::Node) return decl.nodeDecl->function;
        return nullptr;
    }

    llvm::LLVMContext& context;
    llvm::Module& module;
    llvm::IRBuilder<> builder;

    std::unordered_map<std::string, llvm::Value*> namedValues;
    std::unordered_map<std::string, const TypeExpr*> typeAliases;
    bool hadCodegenError = false;
    bool blockTerminated = false; // set once `return` emits a terminator; later stmts in that block are skipped.

    // Struct support. LLVM struct types are created *named*
    // (llvm::StructType::create(..., name)) specifically so structTypes'
    // keys double as the name recoverable from the type itself - but under
    // this project's exclusively-opaque-pointer LLVM usage
    // (PointerType::getUnqual(context) everywhere), a *pointer* to a struct
    // carries no pointee info at all, so "which struct is this value" can
    // never be recovered from an llvm::Value's type once it's behind a
    // pointer. namedValueStructType is the side table that makes that
    // possible anyway - see inferStructTypeName.
    std::unordered_map<std::string, llvm::StructType*> structTypes;
    std::unordered_map<std::string, std::unordered_map<std::string, int>> structFieldIndex; // struct name -> field name -> GEP index
    std::unordered_map<std::string, std::unordered_map<std::string, const TypeExpr*>> structFieldTypes;
    std::unordered_map<std::string, std::string> namedValueStructType; // variable/param name -> struct type name

    // impl-block methods, keyed by the same "TypeName::methodName" scheme
    // compileCall's existing Path handling already produces for lookups.
    std::unordered_map<std::string, const FunctionDecl*> methods;

    // EVERY function/method's FunctionDecl (free functions too, unlike
    // `methods` above), keyed by its LLVM symbol name - lets call-site
    // argument coercion see each parameter's real declared TypeExpr, not
    // just its resolved llvm::Type*. Needed specifically for interface-
    // typed parameters: every interface resolves to the same generic
    // fat-pointer LLVM shape, so "which interface does this parameter
    // want" can only be answered from the original TypeExpr's name, the
    // same "opaque pointer erases identity" problem namedValueStructType
    // already exists to solve, one level up at the call site.
    std::unordered_map<std::string, const FunctionDecl*> functionDeclsByName;

    // `interface Name { fn method(&mut self, ...) -> T ... }` - a named,
    // checked capability contract. Populated by indexInterfaceDecls()
    // before Pass 1, same timing as effectDecls.
    std::map<std::string, InterfaceDecl*> interfaceDecls;

    // One vtable global per (interfaceName, concreteTypeName) pair that has
    // a real `impl InterfaceName for TypeName { ... }` block - built in a
    // Pass 3 after Pass 2 compiles the methods those vtables point at
    // (needs their real llvm::Function addresses to already exist).
    // Keyed by mangleMethodName(interfaceName, typeName) - same composite-
    // key shape already used for methods, just reused for a different pair
    // of names.
    std::unordered_map<std::string, llvm::GlobalVariable*> vtables;

    // variable/param name -> interface name, the fat-pointer-typed sibling
    // of namedValueStructType. A name here holds a genuine 2-word
    // { ptr data, ptr vtable } value (see resolveType's ASTExpr-adjacent
    // interface handling), not a plain struct pointer.
    std::unordered_map<std::string, std::string> namedValueInterfaceType;

    // variable/param name -> pointee type name, for `raw* T`-typed
    // bindings (LANGUAGE_GAPS.md #1). Same reasoning as
    // namedValueStructType: under opaque pointers, `*ptr`'s
    // compileUnary has no way to recover what T is from the compiled
    // llvm::Value alone (a raw pointer's LLVM type carries no pointee
    // info) - only the STATIC Frust type (TypeExpr::isRawPointer/.name)
    // ever knew, so it has to be recorded here at the binding site.
    std::unordered_map<std::string, std::string> namedValueRawPointeeType;

    // variable/param name -> element type name, for `Vector<T>`-typed
    // bindings (LANGUAGE_GAPS.md #3). A Vector<T> value is a pointer to
    // a shared, element-type-erased heap header (vectorHeaderType()) -
    // T only matters for computing element size/stride at each
    // push/get/index site, the same "opaque pointer erases identity,
    // only the static declared type ever knew" reasoning as
    // namedValueStructType/namedValueRawPointeeType. `Vector::new()`
    // has no way to know T on its own (Frust has no real generic
    // function syntax) - only the enclosing `let`'s own type annotation
    // ever carries it, so construction is special-cased in the Let
    // branch of compileExpr, not in compileCall.
    std::unordered_map<std::string, std::string> namedValueVectorElementType;

    // Array<N> (audio-safe fixed-capacity buffer): a plain malloc'd i64[N]
    // pointer with NO length/capacity header at all -- unlike Vector<T>,
    // N is a compile-time constant baked into the type, never grows, and
    // needs no runtime size field for its bounds check to compare against.
    // Recorded per-binding for the same reason namedValueVectorElementType
    // is: an opaque pointer alone can't say how big the buffer behind it
    // is, only the declared type ever knew. Threaded through every save/
    // restore/clear site namedValueVectorElementType already has, in
    // lockstep, so scope handling can't diverge between the two.
    std::unordered_map<std::string, int64_t> namedValueArraySize;

    // Array<N>'s element type name ("i64" for the sugar form, or whatever
    // T is written in Array<T, N>) -- same "opaque pointer erases
    // identity" reasoning as namedValueVectorElementType, threaded through
    // every save/restore/clear site in lockstep with namedValueArraySize.
    std::unordered_map<std::string, std::string> namedValueArrayElementType;

    // A closure value (LANGUAGE_GAPS.md #6) is a fat pointer
    // { ptr code, ptr env } - the exact same shape/mechanism
    // wrapAsInterface already builds for interface dispatch, reused
    // here rather than inventing a second representation. The fat
    // pointer's LLVM type alone can't say what to pass/expect at a
    // call site (opaque pointers again), so a closure-typed binding's
    // real param/return LLVM types are recorded here at the closure
    // literal's construction site and consulted by the call-dispatch
    // path instead of compileIndirectCall's generic (and wrong, for a
    // fat pointer) plain-pointer-callee assumption.
    struct ClosureSignature {
        std::vector<llvm::Type*> paramTypes;
        llvm::Type* returnType = nullptr;
    };
    std::unordered_map<std::string, ClosureSignature> namedValueClosureSignature;
    int closureCounter = 0;

    // `shared T { ... }` (LANGUAGE_GAPS.md #7) - real strong reference
    // counting + automatic scope-exit drop, scoped deliberately: only a
    // shared value that stays entirely within the function that
    // constructed it (through its own nested blocks/if branches/loops)
    // is tracked. Returning one out of its constructing function (via
    // an explicit `return name` or a block's own tail `name`) is
    // recognized and the drop is SKIPPED there - ownership genuinely
    // leaves untouched, never double-counted - but the receiving
    // caller has no way to know it now holds a live strong reference
    // (no call-boundary/return-type tracking this pass), so it will
    // never be dropped by this mechanism either. Worst case is
    // therefore always a LEAK (identical to how `own` already behaves
    // today), never a double-free or use-after-free - a deliberate,
    // safe way to bound scope on the riskiest gap in this file.
    // `namedValueSharedType`: which currently-bound names hold a
    // strong shared reference (flat, function-scoped, same convention
    // as every other namedValue* side table in this file - not itself
    // lexically scoped).
    std::unordered_set<std::string> namedValueSharedType;
    // `sharedScopeStack`: one entry per currently-open `{ ... }` block,
    // holding the shared-owning names `let`-bound directly in that
    // block, in declaration order - drained (in reverse) when that
    // block exits normally, or by compileBreak/compileContinue/Return
    // when control leaves it early.
    std::vector<std::vector<std::string>> sharedScopeStack;
    // `loopSharedScopeDepth`: sharedScopeStack's depth at each loop's
    // entry, parallel to loopStack - compileBreak/compileContinue only
    // drop frames pushed *since* the loop began, never the loop's own
    // enclosing scopes.
    std::vector<size_t> loopSharedScopeDepth;

    // `own T { ... }` automatic scope-exit free (LANGUAGE_GAPS.md #7's
    // remaining piece) - mirrors sharedScopeStack/loopSharedScopeDepth's
    // shape exactly (same push/pop lifecycle, same Block/Return/Break/
    // Continue integration points), but tracks a DIFFERENT, narrower set
    // of names: `own` has exactly one owner and no refcount, so there is
    // no retain/second-owner story the way `shared` has - a name only
    // ever enters ownScopeStack when ownValueEscapes (below) can prove,
    // via a real (if deliberately conservative) AST scan of the rest of
    // its own directly-enclosing block, that it is never passed as a
    // call argument, never rebound to another name, and never referenced
    // at all inside any nested control-flow construct (if/while/loop/
    // for/match/handle) - only a demonstrably straight-line-local value
    // gets a real free() here; anything this scan can't rule out stays
    // permanently un-freed, exactly like `own` already behaved before
    // this feature existed. Worst case is therefore still always a LEAK,
    // never a double-free or use-after-free - same bar `shared` itself
    // was held to.
    std::vector<std::vector<std::string>> ownScopeStack;
    std::vector<size_t> loopOwnScopeDepth;

    // Array and Vector ownership (FrustLang#47; FRUST_LANG_SPEC.md "Array and Vector ownership"). A local Array or Vector
    // binding OWNS its allocation and frees it when its scope exits (block end, every loop iteration, return, break,
    // continue), or before a new value is assigned to it. Passing it to a function, or to a host function, lends it for
    // the call. `let b = a;`, `return a`, a block's tail `a`, `x = a` and a struct field initializer MOVE it: the old
    // binding is dead and using it is a compile error. A parameter, or a binding made from a parameter, a struct field or
    // another binding through an if/match/block, is a BORROW: it is never freed here and can't be returned, stored,
    // moved or assigned to, and the binding it borrows from can't be moved or reassigned while the borrow is in scope. A
    // call that returns an Array or Vector yields a TEMPORARY, freed at the end of its statement unless a let, return,
    // assignment or struct field takes it. A struct's Array and Vector fields belong to the struct: they are freed when
    // an `own` struct is dropped or a `shared` struct's last strong reference goes.
    //
    // Each owned binding and each temporary has a slot: an entry-block alloca that holds the pointer it currently owns,
    // or null. Slots start null, a move or a take stores null, and a free stores null, so a value moved on some paths
    // and not others, or created in only one branch, is still freed exactly once (freeing null does nothing).
    struct CollectionType {
        bool isVector = false;
        std::string elemType;
        int64_t count = 0;
    };
    struct OwnedCollection {
        llvm::AllocaInst* slot = nullptr;
        CollectionType type;
        size_t loopDepth = 0;   // loopStack depth where it was declared: moving it inside a deeper loop is an error
        bool isMut = false;
    };
    struct BorrowedCollection {
        CollectionType type;
        std::set<std::string> origins;   // owned bindings it borrows from (none for a parameter)
    };
    struct TempCollection {
        llvm::AllocaInst* slot = nullptr;
        CollectionType type;
    };
    std::unordered_map<std::string, OwnedCollection> ownedCollections;        // scoped like namedValues
    std::unordered_map<std::string, BorrowedCollection> borrowedCollections;  // scoped like namedValues
    std::set<llvm::AllocaInst*> movedCollectionSlots;                         // flow-sensitive, by slot
    std::vector<std::vector<OwnedCollection>> collectionScopeStack;          // one frame per open block
    std::vector<size_t> loopCollectionScopeDepth;
    std::vector<std::vector<TempCollection>> tempScopeStack;                 // one frame per statement being compiled
    std::vector<size_t> loopTempScopeDepth;
    std::unordered_map<llvm::Value*, std::vector<llvm::AllocaInst*>> tempSlotsOfValue;  // value -> temporaries holding it
    const TypeExpr* currentFnReturnTypeExpr = nullptr;
    // ownValueEscapes needs to scan "the rest of the CURRENT block's
    // statements, after the `let` being compiled" - the Block case below
    // sets these two right before compiling each statement (and restores
    // them around any nested Block's own compile, so a nested block's
    // own escape-scans see ITS OWN remaining statements, not the
    // enclosing block's).
    const std::vector<Expr*>* currentBlockStatements = nullptr;
    size_t currentBlockStatementIndex = 0;

    // `struct Box<T> { ... }` templates (LANGUAGE_GAPS.md #4) - name ->
    // the AST declaration, NOT an LLVM type. indexStructs() does not
    // eagerly create an LLVM struct type for a generic struct's bare
    // name (there's no single real type for "Box" alone - only for a
    // concrete instantiation like "Box<i64>"); this is what
    // getOrCreateMonomorphizedStruct looks up when a concrete use site
    // needs one, lazily, memoized into structTypes/structFieldIndex
    // under the mangled "Box<i64>"-style name so every OTHER struct-
    // handling code path in this file (field access, method calls,
    // sizeof) works on a monomorphized instantiation with zero further
    // special-casing.
    std::unordered_map<std::string, const StructDecl*> genericStructTemplates;

    // `enum Shape { Circle(f64), Rect(f64, f64), Point }` support -
    // LANGUAGE_GAPS.md's algebraic-data-types work. Mirrors the struct
    // machinery above one-to-one rather than a single combined LLVM
    // aggregate type: a concrete enum value is a malloc'd `{ i64 tag,
    // <payload bytes> }` block (built by hand in the EnumVariantNew case,
    // same "header + payload, GEP by hand" technique compileHeapStructLiteral
    // already uses for shared's strong-count header) - there's no single
    // LLVM struct type that fits every variant's differently-shaped
    // payload, so each variant gets its OWN payload struct type instead.
    //
    // enumVariantIndex: enum name (mangled if a generic instantiation) ->
    // variant name -> tag (declaration order).
    std::unordered_map<std::string, std::unordered_map<std::string, int>> enumVariantIndex;
    // enumVariantPayloadType: same keys -> that variant's payload fields
    // as one (unnamed-content, but real) LLVM struct type - what a
    // payload pointer gets bitcast/GEP'd through to read/write fields.
    std::unordered_map<std::string, std::unordered_map<std::string, llvm::StructType*>> enumVariantPayloadType;
    // enumVariantFieldEnumType: same keys -> per-payload-field-index ->
    // the enum name that field statically is, IF it's a direct reference
    // to another (non-generic) enum - what lets a `match` pattern nest
    // through several enum layers in one arm (Node::Pair(Node::Leaf(...),
    // _)). Named v1 scope cut, mirroring genericStructTemplates' own
    // "nested generics not substituted" limitation exactly: a payload
    // field typed as a bare generic parameter (`Some(T)`) is NOT resolved
    // here (nullopt) - such a field can still be bound directly via a
    // plain Binding pattern, just not destructured further in one arm.
    std::unordered_map<std::string, std::unordered_map<std::string, std::vector<std::optional<std::string>>>> enumVariantFieldEnumType;
    // enumVariantFieldStructType: same keys/shape as enumVariantFieldEnumType,
    // but for a payload field that's statically a struct - what lets
    // `Option::Some(f) => f.v` resolve `f`'s struct type so field access
    // works, including through a substituted generic parameter (`Some(T)`
    // with T=Foo resolves here even though enumVariantFieldEnumType
    // deliberately leaves a substituted field unresolved).
    std::unordered_map<std::string, std::unordered_map<std::string, std::vector<std::optional<std::string>>>> enumVariantFieldStructType;
    // enumPayloadSize: enum name -> max variant payload byte size, for
    // sizing the initial malloc (8-byte tag + this).
    std::unordered_map<std::string, uint64_t> enumPayloadSize;
    // variable/param name -> enum type name, the enum-typed sibling of
    // namedValueStructType (same "opaque pointer erases identity, only
    // the static type ever knew" reasoning).
    std::unordered_map<std::string, std::string> namedValueEnumType;
    // `weak T` (LANGUAGE_GAPS.md #7's remaining piece) - variable/param
    // name -> the concrete struct type name it's a weak reference TO
    // (same "opaque pointer erases identity" reasoning as
    // namedValueStructType). A weak-bound name holds the SAME payload
    // pointer a shared reference to that value would - only this table's
    // presence marks it as weak rather than a strong owner, so
    // .upgrade() (compileWeakMethodCall) knows to check strongCount
    // before ever handing the pointer back, instead of trusting it live.
    std::unordered_map<std::string, std::string> namedValueWeakType;
    // `enum Option<T> { Some(T), None }` templates - mirrors
    // genericStructTemplates exactly: name -> the AST declaration, no
    // layout ever built for the bare generic name (getOrCreateMonomorphizedEnum
    // builds it lazily per concrete instantiation).
    std::unordered_map<std::string, const EnumDecl*> genericEnumTemplates;

    // `impl<T> Box<T> { fn get(self) -> T }` templates - LANGUAGE_GAPS.md's
    // generic-impl-methods work. Keyed the same way `methods`/
    // functionDeclsByName already are (mangleMethodName(typeName,
    // methodName)), but against the BARE (unmonomorphized) type name -
    // "Box::get", not "Box<i64>::get". The method's own FunctionDecl
    // doesn't know about the enclosing impl block's generic params at
    // all (only ImplDecl does), so those are carried alongside it here.
    struct GenericMethodTemplate {
        const FunctionDecl* method = nullptr;
        std::vector<std::string> implGenericParams;
    };
    std::unordered_map<std::string, GenericMethodTemplate> genericMethodTemplates;
    // Synthesized `EnumName::VariantName` constructor FunctionDecls (one
    // per variant, reusing Result::ok's existing qualified-path-function
    // convention - LANGUAGE_GAPS.md #5) plus their owned AST storage
    // (compileProgram has no AstArena of its own - see synthesizeEnumVariantConstructor).
    // These get folded into compileProgram's ordinary decl passes
    // (allDecls, below) so a generic variant constructor rides the SAME
    // turbofish + Pass-1.5 machinery Result::ok already uses, with zero
    // new call-site handling.
    std::vector<std::unique_ptr<Decl>> enumVariantConstructorDecls;
    std::vector<std::unique_ptr<FunctionDecl>> enumVariantConstructorFunctions;
    std::vector<std::unique_ptr<Expr>> enumVariantConstructorExprs;
    std::vector<std::unique_ptr<TypeExpr>> enumVariantConstructorTypes;

    // `fn identity<T>(x: T) -> T` templates (LANGUAGE_GAPS.md #4's
    // remaining piece) - mirrors genericStructTemplates exactly: name ->
    // the AST declaration, no signature ever declared under the bare
    // generic name (nothing for module.getFunction("identity") to find -
    // only concrete instantiations like "identity<i64>" are real
    // llvm::Functions, monomorphized lazily by getOrCreateMonomorphizedFunction).
    std::unordered_map<std::string, const FunctionDecl*> genericFunctionTemplates;

    // Monomorphized clones built by getOrCreateMonomorphizedFunction -
    // declareFunctionSignature registers functionDeclsByName[name] =
    // &fn unconditionally, so each clone must outlive the rest of
    // codegen (a stack-local FunctionDecl would leave a dangling
    // pointer there) - kept alive here for exactly that reason, never
    // read back out through this vector itself.
    std::vector<std::unique_ptr<FunctionDecl>> monomorphizedFunctionStorage;

    // Active ONLY while compiling a monomorphized generic function's
    // own signature/body (getOrCreateMonomorphizedFunction sets this,
    // empty otherwise - a no-op for every ordinary function/struct).
    // resolveType/resolveStructTypeName consult this first, so a type
    // named exactly "T" resolves as whatever concrete type this
    // instantiation substitutes it with.
    std::unordered_map<std::string, std::string> currentGenericSubstitution;

    // Recursively rebuilds `type` with every generic-parameter name
    // (per currentGenericSubstitution) replaced, INCLUDING inside
    // nested generic arguments (so `Result<T, E>` substitutes both T
    // and E, not just a bare `T`) - never mutates the original AST
    // node (shared across every call site); returns it UNCHANGED if
    // nothing in the subtree needs substituting, to avoid needless
    // allocation. Replacement nodes are owned by `storage`, which the
    // caller must keep alive for as long as the returned pointer (or
    // anything resolved from it) is in use.
    const TypeExpr* substituteGenericType(const TypeExpr* type, std::vector<std::unique_ptr<TypeExpr>>& storage) {
        if (!type || currentGenericSubstitution.empty()) return type;

        auto subIt = currentGenericSubstitution.find(type->name);
        bool nameChanges = subIt != currentGenericSubstitution.end();

        std::vector<TypeArg> newArgs;
        bool argsChange = false;
        for (auto& arg : type->genericArgs) {
            if (arg.isIntConst || !arg.type) { newArgs.push_back(arg); continue; }
            const TypeExpr* substitutedArg = substituteGenericType(arg.type, storage);
            if (substitutedArg != arg.type) argsChange = true;
            TypeArg newArg = arg;
            newArg.type = const_cast<TypeExpr*>(substitutedArg);
            newArgs.push_back(newArg);
        }

        if (!nameChanges && !argsChange) return type;

        auto replacement = std::make_unique<TypeExpr>(*type);
        if (nameChanges) replacement->name = subIt->second;
        replacement->genericArgs = std::move(newArgs);
        const TypeExpr* result = replacement.get();
        storage.push_back(std::move(replacement));
        return result;
    }

    void indexInterfaceDecls(const Program& prog) {
        for (auto* decl : prog.decls) {
            if (decl->kind == DeclKind::Interface) {
                interfaceDecls[decl->interfaceDecl->name] = decl->interfaceDecl;
            }
        }
    }

    // `manifest "...";` (frust_plugin_host/FrustPluginHost.cpp reads this
    // by name before a plugin is ever JIT-linked or executed - see
    // frust_plugin_load's "no manifest, no load" gate). Emits a
    // PrivateLinkage global under a FIXED name, same pattern as the
    // print_f64 format-string global above - private linkage is fine
    // (and preferred: it never becomes a resolvable extern JIT symbol a
    // plugin's own code could collide with) because the host inspects it
    // directly on the in-memory llvm::Module object, not through the
    // JIT's symbol table. At most one `manifest` decl per program - a
    // second one is a real compile error, not a silent overwrite.
    bool compileManifestDecl(const Program& prog) {
        const ManifestDecl* found = nullptr;
        for (auto* decl : prog.decls) {
            if (decl->kind != DeclKind::Manifest) continue;
            if (found) {
                Diag() << "frust: codegen error: more than one 'manifest' declaration in the same program\n";
                return false;
            }
            found = decl->manifestDecl;
        }
        if (!found) return true; // no manifest decl at all is not a codegen error - the host decides what that means.

        llvm::Constant* jsonConst = llvm::ConstantDataArray::getString(context, found->json);
        new llvm::GlobalVariable(module, jsonConst->getType(), true,
            llvm::GlobalValue::PrivateLinkage, jsonConst, kFrustPluginManifestGlobalName);
        return true;
    }

    // Real bug fixed here, found by direct audit rather than assumed
    // correct: every branch this function couldn't match used to fall
    // through to "int" unconditionally -- a bare generic node parameter
    // (`node pure fn interpolate<T>(...) -> T`), a struct, `Vector<T>`,
    // `Option<T>`, anything not one of the four primitives below, all
    // silently reported as "int" with no error and no indication the
    // claim was false. "any" is the correct fallback instead: it's
    // node_system::DataType::Any on the host side, an already-existing,
    // already-wired wildcard (IsConnectionCompatible already treats it as
    // matching any concrete type on the other end of a wire) -- an honest
    // "no precise type known" rather than a fabricated one. This also
    // means a generic node's own type parameters reflect correctly with
    // zero extra plumbing here: nothing about a name being one of the
    // function's own genericParams needs checking separately, since an
    // unrecognized name of ANY origin now degrades safely to the same
    // honest wildcard instead of a specific false claim.
    static std::string nodeDataType(const TypeExpr* type) {
        if (type == nullptr) return "any";
        if (type->name == "f32" || type->name == "f64") return "float";
        if (type->name == "i32" || type->name == "i64" || type->name == "usize") return "int";
        if (type->name == "bool") return "bool";
        if (type->name == "String" || type->name == "string") return "string";
        return "any";
    }

    // Returns the matching entry of function.genericParams if `type` names
    // one of the function's own type parameters (e.g. `T` in `node pure fn
    // interpolate<T>(...) -> T`), else "". Lets reflection tell a NodeSystem
    // consumer WHICH generic parameter a given pin corresponds to, so it can
    // later resolve a per-instance concrete binding and emit the matching
    // turbofish argument -- see genericParams below for the companion
    // per-node list this keys into.
    static std::string genericParamNameFor(const FunctionDecl& function, const TypeExpr* type) {
        if (type == nullptr) return "";
        for (const auto& param : function.genericParams) {
            if (type->name == param) return param;
        }
        return "";
    }

    // Emits compiler-derived node metadata beside the plugin manifest. The
    // host folds this into its public manifest only after source parsing and
    // codegen have both succeeded, so hand-authored metadata cannot drift
    // from a node's real function declaration.
    bool compileNodeReflection(const Program& prog) {
        std::vector<const NodeDecl*> nodes;
        for (const auto* decl : prog.decls)
            if (decl->kind == DeclKind::Node) nodes.push_back(decl->nodeDecl);
        if (nodes.empty()) return true;

        std::string json = "{\"nodes\":[";
        for (size_t index = 0; index < nodes.size(); ++index) {
            const auto& node = *nodes[index];
            const auto& function = *node.function;
            if (index != 0) json += ',';
            const char* domain = node.kind == NodeKind::Pure ? "core" : "event";
            std::string genericParamsJson = "[";
            for (size_t g = 0; g < function.genericParams.size(); ++g) {
                if (g != 0) genericParamsJson += ',';
                genericParamsJson += "\"" + function.genericParams[g] + "\"";
            }
            genericParamsJson += "]";
            json += "{\"typeName\":\"" + function.name + "\",\"displayName\":\"" + function.name
                + "\",\"category\":\"Core\",\"description\":\"FRust declared node.\",\"frustEntryPoint\":\""
                + function.name + "\",\"requiredCapabilities\":[],\"genericParams\":" + genericParamsJson
                + ",\"domain\":\"" + domain + "\",\"inputs\":[";
            bool hasInput = false;
            if (node.kind != NodeKind::Pure) {
                json += "{\"name\":\"execute\",\"kind\":\"exec\"}";
                hasInput = true;
            }
            for (size_t param = 0; param < function.params.size(); ++param) {
                if (hasInput) json += ',';
                const std::string genericParam = genericParamNameFor(function, function.params[param].type);
                json += "{\"name\":\"" + function.params[param].name + "\",\"kind\":\"data\",\"dataType\":\""
                    + nodeDataType(function.params[param].type) + "\"";
                if (!genericParam.empty()) json += ",\"genericParam\":\"" + genericParam + "\"";
                json += "}";
                hasInput = true;
            }
            json += "],\"outputs\":[";
            if (node.kind == NodeKind::Pure && function.returnType != nullptr) {
                const std::string genericParam = genericParamNameFor(function, function.returnType);
                json += "{\"name\":\"value\",\"kind\":\"data\",\"dataType\":\"" + nodeDataType(function.returnType) + "\"";
                if (!genericParam.empty()) json += ",\"genericParam\":\"" + genericParam + "\"";
                json += "}";
            } else if (node.kind == NodeKind::Callable) {
                json += "{\"name\":\"then\",\"kind\":\"exec\"}";
            } else if (node.kind == NodeKind::Loop) {
                json += "{\"name\":\"body\",\"kind\":\"exec\"},{\"name\":\"completed\",\"kind\":\"exec\"}";
            }
            json += "]}";
        }
        json += "]}";
        llvm::Constant* reflection = llvm::ConstantDataArray::getString(context, json);
        new llvm::GlobalVariable(module, reflection->getType(), true,
            llvm::GlobalValue::PrivateLinkage, reflection, kFrustNodeReflectionGlobalName);
        return true;
    }

    llvm::StructType* fatPointerType() {
        llvm::Type* ptrTy = llvm::PointerType::getUnqual(context);
        return llvm::StructType::get(context, {ptrTy, ptrTy});
    }

    // `{ ptr data, i64 length, i64 capacity }` - the ONE shared,
    // element-type-erased LLVM shape every `Vector<T>` instance uses,
    // regardless of T (LANGUAGE_GAPS.md #3). A Vector<T> value is a
    // pointer to one of these, heap-allocated by compileVectorNew.
    // Anonymous (not llvm::StructType::create with a name) since,
    // unlike user structs, there's no Frust-level name to recover it
    // by - namedValueVectorElementType is what tells push/get/index
    // which element type T to use at each site.
    // Emits `if (idx < 0 || idx >= length) { print "Vector index out of bounds"; exit(1) }` for a Vector<T> header pointer,
    // and leaves the insert point in the in-bounds block. Same panic sequence as the bracket-write check.
    void emitVectorReadBoundsCheck(llvm::Value* headerPtr, llvm::Value* idx) {
        llvm::StructType* hdrTy = vectorHeaderType();
        llvm::Type* ptrTy = llvm::PointerType::getUnqual(context);
        llvm::Type* i64Ty = llvm::Type::getInt64Ty(context);
        llvm::Value* len = builder.CreateLoad(i64Ty, builder.CreateStructGEP(hdrTy, headerPtr, 1), "veclen");
        llvm::Value* idx64 = builder.CreateSExtOrTrunc(idx, i64Ty);
        llvm::Value* ok = builder.CreateAnd(builder.CreateICmpSGE(idx64, llvm::ConstantInt::get(i64Ty, 0)),
                                            builder.CreateICmpSLT(idx64, len));
        llvm::Function* fn = builder.GetInsertBlock()->getParent();
        llvm::BasicBlock* okBB = llvm::BasicBlock::Create(context, "vecread_ok", fn);
        llvm::BasicBlock* panicBB = llvm::BasicBlock::Create(context, "vecread_oob", fn);
        builder.CreateCondBr(ok, okBB, panicBB);
        builder.SetInsertPoint(panicBB);
        llvm::FunctionCallee printFn = module.getOrInsertFunction("frust_print_str",
            llvm::FunctionType::get(llvm::Type::getVoidTy(context), {ptrTy}, false));
        llvm::Constant* msg = llvm::ConstantDataArray::getString(context, "frust: Vector index out of bounds\n");
        auto* msgGlobal = new llvm::GlobalVariable(module, msg->getType(), true, llvm::GlobalValue::PrivateLinkage, msg, ".vec_read_oob_msg");
        builder.CreateCall(printFn, {msgGlobal});
        llvm::FunctionCallee exitFn = module.getOrInsertFunction("exit",
            llvm::FunctionType::get(llvm::Type::getVoidTy(context), {llvm::Type::getInt32Ty(context)}, false));
        builder.CreateCall(exitFn, {llvm::ConstantInt::get(llvm::Type::getInt32Ty(context), 1)});
        builder.CreateUnreachable();
        builder.SetInsertPoint(okBB);
    }

    llvm::StructType* vectorHeaderType() {
        llvm::Type* ptrTy = llvm::PointerType::getUnqual(context);
        llvm::Type* i64Ty = llvm::Type::getInt64Ty(context);
        return llvm::StructType::get(context, {ptrTy, i64Ty, i64Ty});
    }

    // Direct module.getOrInsertFunction wiring for malloc/realloc -
    // same pattern compileProgram's own prologue already uses for
    // printf (print_f64's implementation). Vector<T> is a compiler
    // built-in, not user Frust code, so it doesn't rely on the user's
    // own source having written `extern fn malloc(...)` - the compiler
    // wires these up directly, once, regardless of what the program
    // itself declares.
    llvm::FunctionCallee getMallocFn() {
        llvm::Type* ptrTy = llvm::PointerType::getUnqual(context);
        llvm::Type* i64Ty = llvm::Type::getInt64Ty(context);
        return module.getOrInsertFunction("malloc", llvm::FunctionType::get(ptrTy, {i64Ty}, false));
    }
    llvm::FunctionCallee getReallocFn() {
        llvm::Type* ptrTy = llvm::PointerType::getUnqual(context);
        llvm::Type* i64Ty = llvm::Type::getInt64Ty(context);
        return module.getOrInsertFunction("realloc", llvm::FunctionType::get(ptrTy, {ptrTy, i64Ty}, false));
    }

    // `Vector::new()` - zero-initializes a fresh header (data=null,
    // length=0, capacity=0). The actual element buffer isn't allocated
    // until the first push (compileVectorMethodCall grows from 0 on
    // first use) - an empty Vector<T> that's never pushed to never
    // allocates an element buffer at all, only its small header.
    llvm::Value* compileVectorNew() {
        llvm::StructType* hdrTy = vectorHeaderType();
        llvm::Type* ptrTy = llvm::PointerType::getUnqual(context);
        llvm::Type* i64Ty = llvm::Type::getInt64Ty(context);
        uint64_t hdrSize = module.getDataLayout().getTypeAllocSize(hdrTy);

        llvm::Value* headerPtr = builder.CreateCall(getMallocFn(),
            {llvm::ConstantInt::get(i64Ty, hdrSize)}, "vecheader");

        builder.CreateStore(llvm::ConstantPointerNull::get(llvm::cast<llvm::PointerType>(ptrTy)),
            builder.CreateStructGEP(hdrTy, headerPtr, 0));
        builder.CreateStore(llvm::ConstantInt::get(i64Ty, 0), builder.CreateStructGEP(hdrTy, headerPtr, 1));
        builder.CreateStore(llvm::ConstantInt::get(i64Ty, 0), builder.CreateStructGEP(hdrTy, headerPtr, 2));
        return headerPtr;
    }

    // `Array<N>::new()` - one malloc of exactly N*8 bytes (i64 elements),
    // zero-filled, and never touched again by any allocator call for the
    // rest of that value's life: no header, no length/capacity fields, no
    // push/grow path exists for this type at all. That absence is the
    // actual safety property real-time audio code needs -- see
    // namedValueArraySize's own comment for why this is a distinct type
    // from Vector<T> rather than a Vector<T> with growth disabled.
    // Zero-filled on construction so an audio buffer reads as silence
    // before anything writes into it, not garbage heap contents.
    llvm::Value* compileArrayNew(llvm::Type* elemTy, int64_t count) {
        llvm::Type* i64Ty = llvm::Type::getInt64Ty(context);
        uint64_t elemSize = module.getDataLayout().getTypeAllocSize(elemTy);
        uint64_t totalBytes = elemSize * static_cast<uint64_t>(count);

        llvm::Value* dataPtr = builder.CreateCall(getMallocFn(),
            {llvm::ConstantInt::get(i64Ty, totalBytes)}, "arraydata");
        builder.CreateMemSet(dataPtr, llvm::ConstantInt::get(llvm::Type::getInt8Ty(context), 0),
            totalBytes, llvm::MaybeAlign(elemSize));
        return dataPtr;
    }

    // ---- Array and Vector ownership (FrustLang#47) - see ownedCollections' declaration for the model. ----

    llvm::FunctionCallee getFreeFn() {
        return module.getOrInsertFunction("free",
            llvm::FunctionType::get(llvm::Type::getVoidTy(context), {llvm::PointerType::getUnqual(context)}, false));
    }

    static bool isCollectionTypeName(const std::string& name) { return name == "Vector" || name == "Array"; }

    // 1 = an Array or Vector type (out filled), 0 = not one, -1 = an invalid one (diagnosed).
    int collectionTypeOf(const TypeExpr* type, CollectionType& out) {
        if (!type || type->isRawPointer || !isCollectionTypeName(type->name)) return 0;
        out = CollectionType{};
        if (type->name == "Vector") {
            if (type->genericArgs.size() != 1 || type->genericArgs[0].isIntConst || !type->genericArgs[0].type) return 0;
            out.isVector = true;
            out.elemType = type->genericArgs[0].type->name;
        } else if (!getArrayTypeInfo(type, out.elemType, out.count)) {
            return 0;
        }
        auto subIt = currentGenericSubstitution.find(out.elemType);
        if (subIt != currentGenericSubstitution.end()) out.elemType = subIt->second;
        // Element ownership: an Array or Vector holds plain values. Elements are never owners, so a collection of
        // collections (which would need per-element frees) is rejected rather than leaked.
        if (isCollectionTypeName(out.elemType)) {
            Diag() << "frust: codegen error: an " << type->name << " cannot hold " << out.elemType
                   << " elements - collections of collections are not supported (FRUST_LANG_SPEC.md \"Array and Vector ownership\")\n";
            hadCodegenError = true;
            return -1;
        }
        return 1;
    }

    bool collectionTypeOfName(const std::string& name, CollectionType& out) {
        if (auto it = ownedCollections.find(name); it != ownedCollections.end()) { out = it->second.type; return true; }
        if (auto it = borrowedCollections.find(name); it != borrowedCollections.end()) { out = it->second.type; return true; }
        return false;
    }

    // The Array/Vector type of an expression, when it has one that can be known before compiling it: a collection
    // binding, a FRust call returning one, a collection field, or a block/if/match whose value is one.
    bool inferCollectionType(const Expr* e, CollectionType& out) {
        if (!e) return false;
        switch (e->kind) {
            case ExprKind::Identifier: return collectionTypeOfName(e->text, out);
            case ExprKind::Call: {
                const FunctionDecl* d = calleeDecl(*e);
                return d && !d->isExtern && collectionTypeOf(d->returnType, out) == 1;
            }
            case ExprKind::Member: return collectionTypeOf(inferMemberFieldType(*e), out) == 1;
            case ExprKind::Block: return !e->statements.empty() && inferCollectionType(e->statements.back(), out);
            case ExprKind::If: return inferCollectionType(e->lhs, out) || inferCollectionType(e->elseExpr, out);
            case ExprKind::Match:
                for (auto& arm : e->matchArms) if (inferCollectionType(arm.body, out)) return true;
                return false;
            default: return false;
        }
    }

    void recordCollectionTables(const std::string& name, const CollectionType& t) {
        namedValueVectorElementType.erase(name);
        namedValueArraySize.erase(name);
        namedValueArrayElementType.erase(name);
        if (t.isVector) {
            namedValueVectorElementType[name] = t.elemType;
        } else {
            namedValueArraySize[name] = t.count;
            namedValueArrayElementType[name] = t.elemType;
        }
    }

    // A fresh slot in the current function's entry block, null until something is stored in it.
    llvm::AllocaInst* makeCollectionSlot(const std::string& name) {
        llvm::Function* fn = builder.GetInsertBlock()->getParent();
        llvm::BasicBlock& entry = fn->getEntryBlock();
        llvm::IRBuilder<> tmp(&entry, entry.begin());
        llvm::PointerType* ptrTy = llvm::PointerType::getUnqual(context);
        llvm::AllocaInst* slot = tmp.CreateAlloca(ptrTy, nullptr, name);
        tmp.CreateStore(llvm::ConstantPointerNull::get(ptrTy), slot);
        return slot;
    }

    // Frees one Array (its element block) or Vector (its element block, then its header). Null is a no-op.
    void emitCollectionFree(llvm::Value* ptr, const CollectionType& t) {
        if (!t.isVector) {
            builder.CreateCall(getFreeFn(), {ptr});
            return;
        }
        llvm::PointerType* ptrTy = llvm::PointerType::getUnqual(context);
        llvm::Function* fn = builder.GetInsertBlock()->getParent();
        llvm::BasicBlock* freeBB = llvm::BasicBlock::Create(context, "vecfree", fn);
        llvm::BasicBlock* doneBB = llvm::BasicBlock::Create(context, "vecfree.done", fn);
        builder.CreateCondBr(builder.CreateICmpEQ(ptr, llvm::ConstantPointerNull::get(ptrTy)), doneBB, freeBB);
        builder.SetInsertPoint(freeBB);
        llvm::Value* data = builder.CreateLoad(ptrTy, builder.CreateStructGEP(vectorHeaderType(), ptr, 0), "vecfree.data");
        builder.CreateCall(getFreeFn(), {data});
        builder.CreateCall(getFreeFn(), {ptr});
        builder.CreateBr(doneBB);
        builder.SetInsertPoint(doneBB);
    }

    void dropCollectionSlot(llvm::AllocaInst* slot, const CollectionType& t) {
        llvm::PointerType* ptrTy = llvm::PointerType::getUnqual(context);
        emitCollectionFree(builder.CreateLoad(ptrTy, slot, "drop"), t);
        builder.CreateStore(llvm::ConstantPointerNull::get(ptrTy), slot);
    }

    void dropCollectionFrame(const std::vector<OwnedCollection>& frame) {
        for (auto it = frame.rbegin(); it != frame.rend(); ++it) dropCollectionSlot(it->slot, it->type);
    }

    void dropTempFrame(const std::vector<TempCollection>& frame) {
        for (auto it = frame.rbegin(); it != frame.rend(); ++it) dropCollectionSlot(it->slot, it->type);
    }

    // Every open block frame / statement frame at or past `depth` (return: 0; break/continue: the loop's entry depth).
    void dropCollectionScopesFrom(size_t depth) {
        for (size_t i = collectionScopeStack.size(); i-- > depth; ) dropCollectionFrame(collectionScopeStack[i]);
    }
    void dropTempScopesFrom(size_t depth) {
        for (size_t i = tempScopeStack.size(); i-- > depth; ) dropTempFrame(tempScopeStack[i]);
    }

    // A loop body: anything its own blocks own or its tail leaves behind is freed at the end of every iteration, and
    // break/continue free everything opened since the loop began.
    void enterLoopCollections() {
        loopCollectionScopeDepth.push_back(collectionScopeStack.size());
        loopTempScopeDepth.push_back(tempScopeStack.size());
        tempScopeStack.push_back({});
    }
    void leaveLoopCollections(bool bodyTerminated) {
        if (!bodyTerminated) dropTempFrame(tempScopeStack.back());
        tempScopeStack.pop_back();
        loopCollectionScopeDepth.pop_back();
        loopTempScopeDepth.pop_back();
    }
    void dropCollectionsSinceLoopEntry() {
        if (loopTempScopeDepth.empty() || loopCollectionScopeDepth.empty()) return;
        dropTempScopesFrom(loopTempScopeDepth.back());
        dropCollectionScopesFrom(loopCollectionScopeDepth.back());
    }
    // A loop condition's temporaries are freed once the condition is decided, every time it is evaluated.
    void endConditionTemps() {
        dropTempFrame(tempScopeStack.back());
        tempScopeStack.pop_back();
    }

    // A call's Array/Vector result: owned by a temporary until a let, return, assignment or field takes it, otherwise
    // freed when its statement ends.
    llvm::Value* registerTempCollection(llvm::Value* v, const CollectionType& t) {
        if (tempScopeStack.empty()) tempScopeStack.push_back({});
        llvm::AllocaInst* slot = makeCollectionSlot("tmp.own");
        builder.CreateStore(v, slot);
        tempScopeStack.back().push_back({slot, t});
        tempSlotsOfValue[v] = {slot};
        return v;
    }

    bool isTempCollection(llvm::Value* v) const { return v && tempSlotsOfValue.count(v); }

    // Takes ownership away from the temporaries holding v (they no longer free it).
    bool takeTempCollection(llvm::Value* v) {
        auto it = tempSlotsOfValue.find(v);
        if (it == tempSlotsOfValue.end()) return false;
        llvm::PointerType* ptrTy = llvm::PointerType::getUnqual(context);
        for (llvm::AllocaInst* slot : it->second) builder.CreateStore(llvm::ConstantPointerNull::get(ptrTy), slot);
        tempSlotsOfValue.erase(it);
        return true;
    }

    const FunctionDecl* calleeDecl(const Expr& call) {
        if (!call.lhs) return nullptr;
        std::string name;
        if (call.lhs->kind == ExprKind::Identifier) {
            if (namedValues.count(call.lhs->text)) return nullptr;   // a closure or function value
            name = call.lhs->text;
        } else if (call.lhs->kind == ExprKind::Path) {
            name = call.lhs->pathSegments.front();
            for (size_t i = 1; i < call.lhs->pathSegments.size(); ++i) name += "::" + call.lhs->pathSegments[i];
        } else if (call.lhs->kind == ExprKind::Member) {
            auto typeName = inferStructTypeName(call.lhs->lhs);
            if (!typeName) typeName = inferEnumTypeName(call.lhs->lhs);
            if (!typeName) return nullptr;
            name = mangleMethodName(*typeName, call.lhs->text);
        } else {
            return nullptr;
        }
        auto it = functionDeclsByName.find(name);
        if (it == functionDeclsByName.end() && !currentNamespace.empty()) it = functionDeclsByName.find(currentNamespace + "::" + name);
        return it != functionDeclsByName.end() ? it->second : nullptr;
    }

    llvm::Value* adoptCallResult(const Expr& call, llvm::Value* v) {
        if (!v) return nullptr;
        const FunctionDecl* decl = calleeDecl(call);
        CollectionType t;
        if (decl && !decl->isExtern && collectionTypeOf(decl->returnType, t) == 1) return registerTempCollection(v, t);
        return v;
    }

    // The owned bindings an expression's collection value can refer to, for a borrow made from it.
    void collectionOrigins(const Expr* e, std::set<std::string>& out) {
        if (!e) return;
        switch (e->kind) {
            case ExprKind::Identifier:
                if (ownedCollections.count(e->text)) out.insert(e->text);
                else if (auto it = borrowedCollections.find(e->text); it != borrowedCollections.end())
                    out.insert(it->second.origins.begin(), it->second.origins.end());
                else if (!namedValues.count(e->text)) return;
                else out.insert(e->text);   // a struct binding or parameter: moving or reassigning it ends the borrow too
                break;
            case ExprKind::Member: collectionOrigins(e->lhs, out); break;
            case ExprKind::Block:
                if (!e->statements.empty()) collectionOrigins(e->statements.back(), out);
                break;
            case ExprKind::If: collectionOrigins(e->lhs, out); collectionOrigins(e->elseExpr, out); break;
            case ExprKind::Match: for (auto& arm : e->matchArms) collectionOrigins(arm.body, out); break;
            default: break;
        }
    }

    // An if/match value from several branches: if every branch produced a temporary, the merged value is owned by
    // all of them (whichever ran holds it, the rest hold null); a mix of temporaries and borrows has no single owner.
    bool mergeBranchTemps(llvm::Value* merged, const std::vector<llvm::Value*>& branchValues) {
        size_t temps = 0;
        std::vector<llvm::AllocaInst*> slots;
        for (llvm::Value* v : branchValues) {
            auto it = tempSlotsOfValue.find(v);
            if (it == tempSlotsOfValue.end()) continue;
            ++temps;
            slots.insert(slots.end(), it->second.begin(), it->second.end());
        }
        if (temps == 0) return true;
        if (temps != branchValues.size()) {
            Diag() << "frust: codegen error: the branches of this if/match give an Array or Vector that is new in some "
                   << "branches and borrowed in others - bind each branch's value explicitly\n";
            hadCodegenError = true;
            return false;
        }
        tempSlotsOfValue[merged] = std::move(slots);
        return true;
    }

    bool hasLiveBorrowOf(const std::string& owner) {
        for (auto& [name, b] : borrowedCollections) if (b.origins.count(owner)) return true;
        return false;
    }

    // Checks that the owned binding `name` may be moved out of here; on success marks it moved and nulls its slot.
    bool moveOwnedCollection(const std::string& name, bool leavingFunction = false) {
        auto it = ownedCollections.find(name);
        if (it == ownedCollections.end()) return false;
        if (movedCollectionSlots.count(it->second.slot)) {
            Diag() << "frust: codegen error: '" << name << "' was already moved\n";
            hadCodegenError = true;
            return false;
        }
        if (!leavingFunction && it->second.loopDepth < loopStack.size()) {
            Diag() << "frust: codegen error: cannot move '" << name << "' inside a loop it was declared outside of "
                   << "(it would be moved again on the next iteration)\n";
            hadCodegenError = true;
            return false;
        }
        if (!leavingFunction && hasLiveBorrowOf(name)) {
            Diag() << "frust: codegen error: cannot move '" << name << "' while a borrow of it is in scope\n";
            hadCodegenError = true;
            return false;
        }
        builder.CreateStore(llvm::ConstantPointerNull::get(llvm::PointerType::getUnqual(context)), it->second.slot);
        movedCollectionSlots.insert(it->second.slot);
        return true;
    }

    // A collection value about to be owned by something else (a let, a return, an assignment, a struct field): an
    // owned binding moves, a temporary is taken. Anything else is a borrow and can't be stored.
    bool takeOwnershipOf(const Expr* src, llvm::Value* v, const char* what, bool leavingFunction = false) {
        if (src && src->kind == ExprKind::Identifier && ownedCollections.count(src->text)) return moveOwnedCollection(src->text, leavingFunction);
        if (takeTempCollection(v)) return true;
        Diag() << "frust: codegen error: " << what << " needs an Array or Vector it can own - a new one, a call's "
               << "result or an owned binding (moved), not a borrowed parameter, field or alias\n";
        hadCodegenError = true;
        return false;
    }

    void bindOwnedCollection(const std::string& name, llvm::Value* v, const CollectionType& t, bool isMut) {
        llvm::AllocaInst* slot = makeCollectionSlot(name);
        builder.CreateStore(v, slot);
        OwnedCollection owned{slot, t, loopStack.size(), isMut};
        namedValues[name] = slot;
        ownedCollections[name] = owned;
        borrowedCollections.erase(name);
        if (collectionScopeStack.empty()) collectionScopeStack.push_back({});
        collectionScopeStack.back().push_back(owned);
        recordCollectionTables(name, t);
    }

    void bindBorrowedCollection(const std::string& name, llvm::Value* v, const CollectionType& t, std::set<std::string> origins) {
        namedValues[name] = v;
        ownedCollections.erase(name);
        borrowedCollections[name] = BorrowedCollection{t, std::move(origins)};
        recordCollectionTables(name, t);
    }

    // Frees the Array/Vector fields of a struct about to be released (an `own` drop, or a `shared` value's last strong
    // reference) and nulls them.
    void emitStructCollectionFieldFrees(llvm::Value* payloadPtr, const std::string& typeName) {
        auto typesIt = structFieldTypes.find(typeName);
        auto structIt = structTypes.find(typeName);
        if (typesIt == structFieldTypes.end() || structIt == structTypes.end()) return;
        auto& fieldIndex = structFieldIndex[typeName];
        llvm::PointerType* ptrTy = llvm::PointerType::getUnqual(context);
        for (auto& [fieldName, fieldType] : typesIt->second) {
            CollectionType t;
            if (collectionTypeOf(fieldType, t) != 1) continue;
            auto idxIt = fieldIndex.find(fieldName);
            if (idxIt == fieldIndex.end()) continue;
            llvm::Value* fieldPtr = builder.CreateStructGEP(structIt->second, payloadPtr, idxIt->second);
            emitCollectionFree(builder.CreateLoad(ptrTy, fieldPtr, fieldName + ".drop"), t);
            builder.CreateStore(llvm::ConstantPointerNull::get(ptrTy), fieldPtr);
        }
    }

    bool structHasCollectionFields(const std::string& typeName) {
        auto typesIt = structFieldTypes.find(typeName);
        if (typesIt == structFieldTypes.end()) return false;
        for (auto& [fieldName, fieldType] : typesIt->second) {
            (void)fieldName;
            if (fieldType && !fieldType->isRawPointer && isCollectionTypeName(fieldType->name)) return true;
        }
        return false;
    }

    // `Vector::new()` / `Array::new()` written where the target's type is already known (an assignment or a struct
    // field) - the call site alone can't say T or N. nullptr when `e` is not one of those.
    llvm::Value* compileNewCollectionFor(const Expr* e, const CollectionType& t) {
        if (!e || e->kind != ExprKind::Call || !e->lhs || e->lhs->kind != ExprKind::Path
            || e->lhs->pathSegments.size() != 2 || e->lhs->pathSegments[1] != "new") return nullptr;
        if (t.isVector && e->lhs->pathSegments[0] == "Vector") return compileVectorNew();
        if (!t.isVector && e->lhs->pathSegments[0] == "Array") return compileArrayNew(resolveTypeByName(t.elemType), t.count);
        return nullptr;
    }

    // The value for an Array/Vector slot that will own it: a new collection, a call's result (taken) or an owned
    // binding (moved).
    llvm::Value* compileOwnedCollectionValue(const Expr* e, const CollectionType& t, const char* what) {
        if (llvm::Value* fresh = compileNewCollectionFor(e, t)) return fresh;
        llvm::Value* v = compileExpr(e);
        if (!v) return nullptr;
        if (!takeOwnershipOf(e, v, what)) return nullptr;
        return v;
    }

    // Per-function ownership state: compileFunction and closure bodies start clean and put the enclosing function's
    // state back when they finish (monomorphized methods and closures are compiled in the middle of another function).
    struct CollectionState {
        std::unordered_map<std::string, OwnedCollection> owned;
        std::unordered_map<std::string, BorrowedCollection> borrowed;
        std::set<llvm::AllocaInst*> moved;
        std::vector<std::vector<OwnedCollection>> scopes;
        std::vector<size_t> loopScopes;
        std::vector<std::vector<TempCollection>> temps;
        std::vector<size_t> loopTemps;
        std::unordered_map<llvm::Value*, std::vector<llvm::AllocaInst*>> tempValues;
        const TypeExpr* returnType = nullptr;
    };
    CollectionState takeCollectionState() {
        CollectionState s{std::move(ownedCollections), std::move(borrowedCollections), std::move(movedCollectionSlots),
                          std::move(collectionScopeStack), std::move(loopCollectionScopeDepth), std::move(tempScopeStack),
                          std::move(loopTempScopeDepth), std::move(tempSlotsOfValue), currentFnReturnTypeExpr};
        ownedCollections.clear(); borrowedCollections.clear(); movedCollectionSlots.clear(); collectionScopeStack.clear();
        loopCollectionScopeDepth.clear(); tempScopeStack.clear(); loopTempScopeDepth.clear(); tempSlotsOfValue.clear();
        currentFnReturnTypeExpr = nullptr;
        return s;
    }
    void putCollectionState(CollectionState&& s) {
        ownedCollections = std::move(s.owned); borrowedCollections = std::move(s.borrowed); movedCollectionSlots = std::move(s.moved);
        collectionScopeStack = std::move(s.scopes); loopCollectionScopeDepth = std::move(s.loopScopes);
        tempScopeStack = std::move(s.temps); loopTempScopeDepth = std::move(s.loopTemps); tempSlotsOfValue = std::move(s.tempValues);
        currentFnReturnTypeExpr = s.returnType;
    }
    struct CollectionStateScope {
        Codegen& cg;
        CollectionState saved;
        explicit CollectionStateScope(Codegen& c) : cg(c), saved(c.takeCollectionState()) {}
        ~CollectionStateScope() { cg.putCollectionState(std::move(saved)); }
    };

    // Starts a function or closure body: parameters of Array/Vector type are borrows; the base frames catch anything
    // created outside any block.
    bool beginCollectionFunction(const TypeExpr* returnType, const std::vector<Param>& params) {
        currentFnReturnTypeExpr = returnType;
        collectionScopeStack.push_back({});
        tempScopeStack.push_back({});
        CollectionType t;
        if (collectionTypeOf(returnType, t) < 0) return false;
        for (auto& p : params) {
            int c = collectionTypeOf(p.type, t);
            if (c < 0) return false;
            if (c == 1) borrowedCollections[p.name] = BorrowedCollection{t, {}};
        }
        return true;
    }

    // Ends a function or closure body that fell off its end with `result`: a returned Array/Vector must be owned
    // (taken), then the base frames are freed. False on an error (diagnosed).
    bool endCollectionFunction(llvm::Value* result) {
        CollectionType t;
        if (result && collectionTypeOf(currentFnReturnTypeExpr, t) == 1 && !takeTempCollection(result)) {
            Diag() << "frust: codegen error: a function can only return an Array or Vector it owns - a new one, a "
                   << "call's result or a local binding, not a parameter, field or borrow\n";
            hadCodegenError = true;
            return false;
        }
        dropTempScopesFrom(0);
        dropCollectionScopesFrom(0);
        return true;
    }

    bool getArrayTypeInfo(const TypeExpr* type, std::string& elemTypeName, int64_t& count) {
        if (!type || type->name != "Array") return false;
        const auto& genArgs = type->genericArgs;
        if (genArgs.size() == 1 && genArgs[0].isIntConst) {
            elemTypeName = "i64";
            count = genArgs[0].intConst;
            return true;
        }
        if (genArgs.size() == 2 && !genArgs[0].isIntConst && genArgs[0].type && genArgs[1].isIntConst) {
            elemTypeName = genArgs[0].type->name;
            count = genArgs[1].intConst;
            return true;
        }
        return false;
    }

    bool recordArrayBinding(const std::string& name, const TypeExpr* type) {
        std::string elemTypeName;
        int64_t count = 0;
        if (!getArrayTypeInfo(type, elemTypeName, count)) return false;
        if (count <= 0) {
            Diag() << "frust: codegen error: Array<" << count << "> - size must be a positive integer\n";
            return false;
        }
        namedValueArraySize[name] = count;
        namedValueArrayElementType[name] = elemTypeName;
        return true;
    }

    const TypeExpr* inferMemberFieldType(const Expr& member) {
        if (member.kind != ExprKind::Member) return nullptr;
        auto typeName = inferStructTypeName(member.lhs);
        if (!typeName) return nullptr;
        auto structIt = structFieldTypes.find(*typeName);
        if (structIt == structFieldTypes.end()) return nullptr;
        auto fieldIt = structIt->second.find(member.text);
        return fieldIt != structIt->second.end() ? fieldIt->second : nullptr;
    }

    void emitArrayBoundsCheck(llvm::Value* idx, int64_t count, const char* okName, const char* panicName, const char* globalName) {
        llvm::Type* i64Ty = llvm::Type::getInt64Ty(context);
        llvm::Value* idxOk = builder.CreateAnd(
            builder.CreateICmpSGE(idx, llvm::ConstantInt::get(i64Ty, 0)),
            builder.CreateICmpSLT(idx, llvm::ConstantInt::get(i64Ty, count)));

        llvm::Function* theFunction = builder.GetInsertBlock()->getParent();
        llvm::BasicBlock* okBB = llvm::BasicBlock::Create(context, okName, theFunction);
        llvm::BasicBlock* panicBB = llvm::BasicBlock::Create(context, panicName, theFunction);
        builder.CreateCondBr(idxOk, okBB, panicBB);

        builder.SetInsertPoint(panicBB);
        llvm::Type* ptrTy = llvm::PointerType::getUnqual(context);
        llvm::FunctionCallee printFn = module.getOrInsertFunction("frust_print_str",
            llvm::FunctionType::get(llvm::Type::getVoidTy(context), {ptrTy}, false));
        llvm::Constant* msgConst = llvm::ConstantDataArray::getString(context, "frust: Array index out of bounds\n");
        auto* msgGlobal = new llvm::GlobalVariable(module, msgConst->getType(), true, llvm::GlobalValue::PrivateLinkage, msgConst, globalName);
        builder.CreateCall(printFn, {msgGlobal});
        llvm::FunctionCallee exitFn = module.getOrInsertFunction("exit",
            llvm::FunctionType::get(llvm::Type::getVoidTy(context), {llvm::Type::getInt32Ty(context)}, false));
        builder.CreateCall(exitFn, {llvm::ConstantInt::get(llvm::Type::getInt32Ty(context), 1)});
        builder.CreateUnreachable();

        builder.SetInsertPoint(okBB);
    }

    llvm::Value* compileArrayElementLoad(llvm::Value* dataPtr, llvm::Value* idx, llvm::Type* elemTy, int64_t count) {
        emitArrayBoundsCheck(idx, count, "arrayread_ok", "arrayread_oob", ".array_oob_msg");
        llvm::Value* elemPtr = builder.CreateGEP(elemTy, dataPtr, idx, "arrayelemptr");
        return builder.CreateLoad(elemTy, elemPtr, "arrayindex");
    }

    llvm::Value* compileArrayElementStore(llvm::Value* dataPtr, llvm::Value* idx, llvm::Value* val, llvm::Type* elemTy, int64_t count) {
        emitArrayBoundsCheck(idx, count, "arraywrite_ok", "arraywrite_oob", ".array_oob_msg_write");
        val = coerceToType(val, elemTy);
        llvm::Value* elemPtr = builder.CreateGEP(elemTy, dataPtr, idx, "arrayelemptr");
        builder.CreateStore(val, elemPtr);
        return val;
    }

    // `receiver.push(x)` / `.len()` / `.get(i)` - the only three
    // Vector<T> operations this pass ships (LANGUAGE_GAPS.md #3).
    // `push` grows the element buffer (realloc, doubling from a base
    // capacity of 4) exactly when length == capacity, matching the
    // standard amortized-growth strategy - no PHI needed for the
    // conditional grow: both the grow and no-grow paths converge on
    // the same afterGrowBB and the element pointer is always computed
    // AFTER that point by re-loading the (possibly just-updated) data
    // field, so it's correct either way without merging SSA values by
    // hand.
    llvm::Value* compileVectorMethodCall(const Expr& expr, const Expr& member, const std::string& elemTypeName) {
        llvm::Value* headerPtr = compileExpr(member.lhs);
        if (!headerPtr) return nullptr;

        llvm::StructType* hdrTy = vectorHeaderType();
        llvm::Type* elemTy = resolveTypeByName(elemTypeName);
        llvm::Type* ptrTy = llvm::PointerType::getUnqual(context);
        llvm::Type* i64Ty = llvm::Type::getInt64Ty(context);
        llvm::Value* dataFieldPtr = builder.CreateStructGEP(hdrTy, headerPtr, 0);
        llvm::Value* lenFieldPtr = builder.CreateStructGEP(hdrTy, headerPtr, 1);
        llvm::Value* capFieldPtr = builder.CreateStructGEP(hdrTy, headerPtr, 2);

        if (member.text == "len") {
            if (!expr.args.empty()) {
                Diag() << "frust: codegen error: Vector<T>'s 'len' takes no arguments\n";
                return nullptr;
            }
            return builder.CreateLoad(i64Ty, lenFieldPtr, "veclen");
        }

        if (member.text == "get") {
            if (expr.args.size() != 1) {
                Diag() << "frust: codegen error: Vector<T>'s 'get' takes exactly 1 argument\n";
                return nullptr;
            }
            llvm::Value* idx = compileExpr(expr.args[0]);
            if (!idx) return nullptr;
            emitVectorReadBoundsCheck(headerPtr, idx);
            llvm::Value* dataPtr = builder.CreateLoad(ptrTy, dataFieldPtr, "vecdata");
            llvm::Value* elemPtr = builder.CreateGEP(elemTy, dataPtr, idx, "vecelemptr");
            return builder.CreateLoad(elemTy, elemPtr, "vecget");
        }

        if (member.text == "push") {
            if (expr.args.size() != 1) {
                Diag() << "frust: codegen error: Vector<T>'s 'push' takes exactly 1 argument\n";
                return nullptr;
            }
            llvm::Value* val = compileExpr(expr.args[0]);
            if (!val) return nullptr;
            val = coerceToType(val, elemTy);

            llvm::Value* length = builder.CreateLoad(i64Ty, lenFieldPtr, "veclen");
            llvm::Value* capacity = builder.CreateLoad(i64Ty, capFieldPtr, "veccap");

            llvm::Function* theFunction = builder.GetInsertBlock()->getParent();
            llvm::BasicBlock* growBB = llvm::BasicBlock::Create(context, "vecgrow", theFunction);
            llvm::BasicBlock* afterGrowBB = llvm::BasicBlock::Create(context, "vecgrowdone", theFunction);
            llvm::Value* needsGrow = builder.CreateICmpEQ(length, capacity, "vecneedsgrow");
            builder.CreateCondBr(needsGrow, growBB, afterGrowBB);

            builder.SetInsertPoint(growBB);
            llvm::Value* isZero = builder.CreateICmpEQ(capacity, llvm::ConstantInt::get(i64Ty, 0), "veccapzero");
            llvm::Value* doubled = builder.CreateMul(capacity, llvm::ConstantInt::get(i64Ty, 2), "vecdoubled");
            llvm::Value* newCapacity = builder.CreateSelect(isZero, llvm::ConstantInt::get(i64Ty, 4), doubled, "vecnewcap");
            uint64_t elemSize = module.getDataLayout().getTypeAllocSize(elemTy);
            llvm::Value* newByteSize = builder.CreateMul(newCapacity, llvm::ConstantInt::get(i64Ty, elemSize), "vecnewbytes");
            llvm::Value* oldData = builder.CreateLoad(ptrTy, dataFieldPtr, "vecolddata");
            llvm::Value* newData = builder.CreateCall(getReallocFn(), {oldData, newByteSize}, "vecnewdata");
            builder.CreateStore(newData, dataFieldPtr);
            builder.CreateStore(newCapacity, capFieldPtr);
            builder.CreateBr(afterGrowBB);

            builder.SetInsertPoint(afterGrowBB);
            llvm::Value* dataPtr = builder.CreateLoad(ptrTy, dataFieldPtr, "vecdata");
            llvm::Value* elemPtr = builder.CreateGEP(elemTy, dataPtr, length, "vecelemptr");
            builder.CreateStore(val, elemPtr);
            llvm::Value* newLength = builder.CreateAdd(length, llvm::ConstantInt::get(i64Ty, 1), "vecnewlen");
            builder.CreateStore(newLength, lenFieldPtr);
            return newLength;
        }

        Diag() << "frust: codegen error: Vector<T> has no method '" << member.text << "'\n";
        return nullptr;
    }

    // (continueTarget, breakTarget) per enclosing loop, innermost last.
    std::vector<std::pair<llvm::BasicBlock*, llvm::BasicBlock*>> loopStack;

    llvm::Value* currentCoroHandle = nullptr;
    llvm::Value* currentPromiseAlloc = nullptr;
    llvm::Value* currentCoroId = nullptr;
    llvm::BasicBlock* currentCleanupBB = nullptr;
    llvm::BasicBlock* currentSuspendBB = nullptr;
    llvm::Type* currentFnRetType = nullptr;
    
    llvm::Value* currentActiveHandleForResume = nullptr;
    llvm::Value* currentActivePromiseForResume = nullptr;

    // Populated by indexEffectDecls() before any perform/handle codegen
    // - real declared param types for each `effect Name(...)`, needed so
    // compilePerform/compileHandle can pack/unpack more than one
    // argument, of the actual declared type, instead of always assuming
    // "exactly one f64." Without this, `effect Log(msg: String)` (the
    // spec's own example) can't work - a String silently truncated
    // through a double-typed slot.
    std::map<std::string, EffectDecl*> effectDecls;

    void indexEffectDecls(const Program& prog) {
        for (auto* decl : prog.decls) {
            if (decl->kind == DeclKind::Effect) {
                effectDecls[decl->effectDecl->name] = decl->effectDecl;
            }
        }
    }

    llvm::StructType* getPromiseType() {
        // { i32 effect_id, ptr arg_buffer, f64 resume_val, f64 return_val }
        // arg_buffer points to a malloc'd buffer holding one 8-byte slot
        // per performed argument, each slot storing that argument's own
        // real type (not forced through f64) - see compilePerform/
        // compileHandle. Null when the effect takes no arguments.
        // resume_val/return_val stay f64-only for this pass - not
        // needed by the spec's own effect examples, which only need the
        // *argument* side to carry a real type.
        return llvm::StructType::get(context, {
            llvm::Type::getInt32Ty(context),
            llvm::PointerType::getUnqual(context),
            llvm::Type::getDoubleTy(context),
            llvm::Type::getDoubleTy(context)
        });
    }

    void indexTypeAliases(const Program& prog) {
        for (auto* decl : prog.decls)
            if (decl->kind == DeclKind::TypeAlias)
                typeAliases[decl->typeAliasDecl->name] = decl->typeAliasDecl->aliasedType;
    }

    // Must run before any function/method signature is declared - param and
    // return types can name a struct, and resolveType needs structTypes
    // populated to resolve them.
    void indexStructs(const Program& prog) {
        // First pass: register every concrete struct name as an opaque LLVM
        // struct before resolving ANY field type. This matters for normal
        // forward references and for Frate cross-pod imports where the
        // importing pod's own source files are compiled before imported pod
        // source files. Without this, a field like `position: Vec3f` could
        // be resolved before imported `struct Vec3f` had been seen, falling
        // through to the old unknown-type i64 fallback and later tripping an
        // LLVM bad-signature assert.
        for (auto* decl : prog.decls) {
            if (decl->kind != DeclKind::Struct) continue;
            const StructDecl& sd = *decl->structDecl;

            // `struct Box<T> { ... }` (LANGUAGE_GAPS.md #4) - no single
            // real LLVM type exists for "Box" alone (field types can
            // reference T, which isn't a real type until a concrete use
            // site supplies one). Remember the template; monomorphize
            // lazily per concrete instantiation instead - see
            // getOrCreateMonomorphizedStruct.
            if (!sd.genericParams.empty()) {
                genericStructTemplates[sd.name] = &sd;
                continue;
            }

            if (!structTypes.count(sd.name)) {
                structTypes[sd.name] = llvm::StructType::create(context, sd.name);
            }
        }

        // Second pass: now that every concrete struct name is registered,
        // resolve field layouts. LLVM named structs can be created opaque
        // and have their bodies filled once.
        for (auto* decl : prog.decls) {
            if (decl->kind != DeclKind::Struct) continue;
            const StructDecl& sd = *decl->structDecl;
            if (!sd.genericParams.empty()) continue;

            std::vector<llvm::Type*> fieldTypes;
            auto& fieldIndex = structFieldIndex[sd.name];
            auto& fieldTypeMap = structFieldTypes[sd.name];
            fieldIndex.clear();
            fieldTypeMap.clear();
            for (size_t i = 0; i < sd.fields.size(); ++i) {
                fieldTypes.push_back(resolveType(sd.fields[i].type));
                fieldIndex[sd.fields[i].name] = static_cast<int>(i);
                fieldTypeMap[sd.fields[i].name] = sd.fields[i].type;
            }
            if (auto* structTy = structTypes[sd.name]; structTy && structTy->isOpaque()) {
                structTy->setBody(fieldTypes);
            }
        }
    }

    // First pass over enums, before indexStructs: every enum's name (and its
    // variants' tags, which need no types) is registered, so resolveType knows
    // an enum named anywhere in the program - enums are pointer-represented,
    // so naming one needs no layout. indexEnums fills in the payloads after.
    void declareEnumNames(const Program& prog) {
        for (auto* decl : prog.decls) {
            if (decl->kind != DeclKind::Enum) continue;
            const EnumDecl& ed = *decl->enumDecl;
            if (!ed.genericParams.empty()) {
                genericEnumTemplates[ed.name] = &ed;
                continue;
            }
            auto& variantIndex = enumVariantIndex[ed.name];
            for (size_t i = 0; i < ed.variants.size(); ++i) {
                variantIndex[ed.variants[i].name] = static_cast<int>(i);
            }
        }
    }

    // Must precede signature declaration below, same reason as indexStructs
    // - param/return types can name an enum. Also synthesizes every
    // variant's `EnumName::VariantName` constructor FunctionDecl here (see
    // synthesizeEnumVariantConstructor) - LANGUAGE_GAPS.md's algebraic-
    // data-types work.
    void indexEnums(const Program& prog) {
        for (auto* decl : prog.decls) {
            if (decl->kind != DeclKind::Enum) continue;
            const EnumDecl& ed = *decl->enumDecl;

            if (!ed.genericParams.empty()) {
                // Mirrors genericStructTemplates: no layout built for the
                // bare generic name - getOrCreateMonomorphizedEnum builds
                // it lazily per concrete instantiation instead.
                genericEnumTemplates[ed.name] = &ed;
            } else {
                auto& variantIndex = enumVariantIndex[ed.name];
                auto& payloadTypes = enumVariantPayloadType[ed.name];
                auto& fieldEnumTypes = enumVariantFieldEnumType[ed.name];
                auto& fieldStructTypes = enumVariantFieldStructType[ed.name];
                uint64_t maxPayloadSize = 0;
                for (size_t i = 0; i < ed.variants.size(); ++i) {
                    const EnumVariant& v = ed.variants[i];
                    variantIndex[v.name] = static_cast<int>(i);
                    std::vector<llvm::Type*> llvmFieldTypes;
                    std::vector<std::optional<std::string>> fieldEnums;
                    std::vector<std::optional<std::string>> fieldStructs;
                    for (auto* t : v.payloadTypes) {
                        llvmFieldTypes.push_back(resolveType(t));
                        fieldEnums.push_back(enumVariantIndex.count(t->name) ? std::optional<std::string>(t->name) : std::nullopt);
                        fieldStructs.push_back(structTypes.count(t->name) ? std::optional<std::string>(t->name) : std::nullopt);
                    }
                    llvm::StructType* payloadTy = llvm::StructType::create(context, llvmFieldTypes, ed.name + "::" + v.name);
                    payloadTypes[v.name] = payloadTy;
                    fieldEnumTypes[v.name] = std::move(fieldEnums);
                    fieldStructTypes[v.name] = std::move(fieldStructs);
                    uint64_t size = module.getDataLayout().getTypeAllocSize(payloadTy);
                    if (size > maxPayloadSize) maxPayloadSize = size;
                }
                enumPayloadSize[ed.name] = maxPayloadSize;
            }

            for (const EnumVariant& variant : ed.variants) {
                synthesizeEnumVariantConstructor(ed, variant);
            }
        }
    }

    // Builds one `EnumName::VariantName` FunctionDecl (constructor sugar,
    // mirroring Result::ok/Option::some's existing qualified-path-function
    // convention exactly - LANGUAGE_GAPS.md #5) and appends it to
    // enumVariantConstructorDecls so compileProgram's ordinary Pass 0.5/1/
    // 1.5/2 loops pick it up like any other function - a generic enum's
    // constructor is generic too (genericParams = the enum's own), so it
    // rides the EXISTING turbofish + Pass-1.5 monomorphization machinery
    // with zero new call-site handling. The body is a single
    // ExprKind::EnumVariantNew node (see that codegen case) - the actual
    // malloc/tag/payload-store logic isn't expressible as ordinary Frust
    // source, so it's hand-built there instead of parsed.
    void synthesizeEnumVariantConstructor(const EnumDecl& ed, const EnumVariant& variant) {
        auto fn = std::make_unique<FunctionDecl>();
        fn->name = ed.name + "::" + variant.name;
        fn->genericParams = ed.genericParams;
        for (size_t i = 0; i < variant.payloadTypes.size(); ++i) {
            fn->params.push_back(Param{ "arg" + std::to_string(i), variant.payloadTypes[i], SourceLoc{} });
        }

        auto returnType = std::make_unique<TypeExpr>();
        returnType->name = ed.name;
        for (auto& gp : ed.genericParams) {
            auto argType = std::make_unique<TypeExpr>();
            argType->name = gp;
            returnType->genericArgs.push_back(TypeArg{ false, 0, argType.get() });
            enumVariantConstructorTypes.push_back(std::move(argType));
        }
        fn->returnType = returnType.get();
        enumVariantConstructorTypes.push_back(std::move(returnType));

        auto body = std::make_unique<Expr>();
        body->kind = ExprKind::EnumVariantNew;
        body->text = variant.name;
        body->typeAnnotation = fn->returnType;
        for (size_t i = 0; i < variant.payloadTypes.size(); ++i) {
            auto argExpr = std::make_unique<Expr>();
            argExpr->kind = ExprKind::Identifier;
            argExpr->text = "arg" + std::to_string(i);
            body->args.push_back(argExpr.get());
            enumVariantConstructorExprs.push_back(std::move(argExpr));
        }
        fn->body = body.get();
        enumVariantConstructorExprs.push_back(std::move(body));

        FunctionDecl* fnPtr = fn.get();
        enumVariantConstructorFunctions.push_back(std::move(fn));

        auto declWrapper = std::make_unique<Decl>();
        declWrapper->kind = DeclKind::Function;
        declWrapper->functionDecl = fnPtr;
        enumVariantConstructorDecls.push_back(std::move(declWrapper));
    }

    // Lazily monomorphizes a generic enum's layout the first time a
    // concrete instantiation is actually needed - mirrors
    // getOrCreateMonomorphizedStruct exactly. Substitution is the same
    // flat name->name replacement on a payload field's declared type name
    // (nested generics not substituted - see enumVariantFieldEnumType's
    // own comment for the matching, deliberate pattern-nesting scope cut).
    bool getOrCreateMonomorphizedEnum(const std::string& baseName,
                                        const std::vector<std::string>& concreteArgNames) {
        std::string mangled = monomorphizedStructName(baseName, concreteArgNames);
        if (enumVariantIndex.count(mangled)) return true;

        auto templateIt = genericEnumTemplates.find(baseName);
        if (templateIt == genericEnumTemplates.end()) {
            Diag() << "frust: codegen error: '" << baseName << "' is not a generic enum\n";
            return false;
        }
        const EnumDecl& templateDecl = *templateIt->second;
        if (templateDecl.genericParams.size() != concreteArgNames.size()) {
            Diag() << "frust: codegen error: '" << baseName << "' expects "
                       << templateDecl.genericParams.size() << " type argument(s), got "
                       << concreteArgNames.size() << "\n";
            return false;
        }

        std::unordered_map<std::string, std::string> substitution;
        for (size_t i = 0; i < templateDecl.genericParams.size(); ++i) {
            substitution[templateDecl.genericParams[i]] = concreteArgNames[i];
        }

        auto& variantIndex = enumVariantIndex[mangled];
        auto& payloadTypes = enumVariantPayloadType[mangled];
        auto& fieldEnumTypes = enumVariantFieldEnumType[mangled];
        auto& fieldStructTypes = enumVariantFieldStructType[mangled];
        uint64_t maxPayloadSize = 0;
        for (size_t i = 0; i < templateDecl.variants.size(); ++i) {
            const EnumVariant& v = templateDecl.variants[i];
            variantIndex[v.name] = static_cast<int>(i);
            std::vector<llvm::Type*> llvmFieldTypes;
            std::vector<std::optional<std::string>> fieldEnums;
            std::vector<std::optional<std::string>> fieldStructs;
            for (auto* t : v.payloadTypes) {
                auto subIt = substitution.find(t->name);
                llvm::Type* fieldTy = (subIt != substitution.end()) ? resolveTypeByName(subIt->second) : resolveType(t);
                llvmFieldTypes.push_back(fieldTy);
                // A substituted (generic-parameter) field isn't resolved to
                // an enum name here - see this map's own header comment.
                fieldEnums.push_back((subIt == substitution.end() && enumVariantIndex.count(t->name))
                    ? std::optional<std::string>(t->name) : std::nullopt);
                // Unlike fieldEnums above, a substituted field's CONCRETE
                // type (e.g. T=Foo) is resolved here - this is what lets
                // `Option::Some(f) => f.v` know `f` is a `Foo` even though
                // the template only ever wrote `Some(T)`.
                const std::string& concreteName = (subIt != substitution.end()) ? subIt->second : t->name;
                fieldStructs.push_back(structTypes.count(concreteName) ? std::optional<std::string>(concreteName) : std::nullopt);
            }
            llvm::StructType* payloadTy = llvm::StructType::create(context, llvmFieldTypes, mangled + "::" + v.name);
            payloadTypes[v.name] = payloadTy;
            fieldEnumTypes[v.name] = std::move(fieldEnums);
            fieldStructTypes[v.name] = std::move(fieldStructs);
            uint64_t size = module.getDataLayout().getTypeAllocSize(payloadTy);
            if (size > maxPayloadSize) maxPayloadSize = size;
        }
        enumPayloadSize[mangled] = maxPayloadSize;
        return true;
    }

    // `impl<T> Box<T> { ... }` (LANGUAGE_GAPS.md's generic-impl-methods
    // work) - remembers each method as a template, keyed by the BARE type
    // name, mirroring indexStructs'/indexEnums' own "don't eagerly declare
    // a signature that needs a concrete type to even resolve" convention.
    // Scoped to plain inherent impls only (interfaceName always empty
    // here - see the grammar's own comment on why a generic interface
    // impl isn't attempted in this pass).
    void indexGenericImplTemplates(const Program& prog) {
        for (auto* decl : prog.decls) {
            if (decl->kind != DeclKind::Impl || decl->implDecl->genericParams.empty()) continue;
            const ImplDecl& impl = *decl->implDecl;
            for (auto* m : impl.methods) {
                genericMethodTemplates[mangleMethodName(impl.typeName, m->name)] = GenericMethodTemplate{ m, impl.genericParams };
            }
        }
    }

    // Reverse of monomorphizedStructName - splits "Base<a,b>" back into
    // ("Base", ["a","b"]). Safe for this codebase's actual scope: a
    // concrete type ARGUMENT is always a flat type name (resolveType's
    // own generic-instantiation branch takes `arg.type->name` directly,
    // never recursing into that argument's OWN genericArgs - a real,
    // separate, pre-existing scope limit on nested generics, not new
    // here), so a naive split on the first "<" then top-level "," can't
    // be fooled by a nested "<...>" that would otherwise need bracket-
    // depth tracking.
    static bool splitMonomorphizedName(const std::string& mangled, std::string& baseOut, std::vector<std::string>& argsOut) {
        auto lt = mangled.find('<');
        if (lt == std::string::npos || mangled.empty() || mangled.back() != '>') return false;
        baseOut = mangled.substr(0, lt);
        std::string argsStr = mangled.substr(lt + 1, mangled.size() - lt - 2);
        argsOut.clear();
        size_t start = 0;
        while (start <= argsStr.size()) {
            size_t comma = argsStr.find(',', start);
            if (comma == std::string::npos) { argsOut.push_back(argsStr.substr(start)); break; }
            argsOut.push_back(argsStr.substr(start, comma - start));
            start = comma + 1;
        }
        return true;
    }

    // Lazily monomorphizes a generic impl method the first time it's
    // actually called on a concrete instantiation (compileMethodCall) -
    // mirrors getOrCreateMonomorphizedFunction exactly, one level up: the
    // clone's selfTypeName becomes the MANGLED concrete type ("Box<i64>",
    // not "Box"), so declareFunctionSignature's existing mangleMethodName
    // call produces exactly the "Box<i64>::get" name compileMethodCall's
    // plain lookup already expects - zero changes needed to method
    // dispatch beyond adding this as a fallback when that plain lookup
    // misses. currentGenericSubstitution carries T -> the concrete arg
    // through resolveType/resolveStructTypeName exactly like a generic
    // free function's own monomorphization already does.
    llvm::Function* getOrCreateMonomorphizedMethod(const std::string& baseTypeName, const std::string& methodName,
                                                      const std::vector<std::string>& concreteArgNames) {
        std::string mangledType = monomorphizedStructName(baseTypeName, concreteArgNames);
        std::string mangledMethod = mangleMethodName(mangledType, methodName);
        if (llvm::Function* existing = module.getFunction(mangledMethod)) return existing;

        auto templateIt = genericMethodTemplates.find(mangleMethodName(baseTypeName, methodName));
        if (templateIt == genericMethodTemplates.end()) return nullptr; // not a generic method - caller reports its own "no such method" error

        const GenericMethodTemplate& tmpl = templateIt->second;
        if (tmpl.implGenericParams.size() != concreteArgNames.size()) {
            Diag() << "frust: codegen error: '" << baseTypeName << "' expects "
                       << tmpl.implGenericParams.size() << " type argument(s), got "
                       << concreteArgNames.size() << "\n";
            return nullptr;
        }

        auto mono = std::make_unique<FunctionDecl>(*tmpl.method);
        mono->selfTypeName = mangledType;
        mono->isMethod = true;
        FunctionDecl* monoPtr = mono.get();
        monomorphizedFunctionStorage.push_back(std::move(mono));

        // Unlike a generic FREE function (pre-scanned and monomorphized
        // entirely in Pass 1.5, before any Pass-2 body starts compiling -
        // see getOrCreateMonomorphizedFunction's own comment on why that
        // matters), a generic METHOD's concrete instantiation can only be
        // known once its receiver's STATIC type is known, which in
        // general needs the caller's own body compilation already under
        // way (a `let`-bound local's type, say) - so this genuinely IS
        // called reentrantly, from inside compileMethodCall, itself
        // called mid-compilation of whatever function is calling this
        // method. compileFunction unconditionally clears namedValues (and
        // its sibling side tables) - without saving/restoring around it
        // here, compiling THIS method's body would wipe out the CALLER's
        // own in-progress locals. Mirrors compileClosureLiteral's
        // trampoline save/restore exactly, for the same reason.
        auto savedIP = builder.saveIP();
        auto savedNamedValues = namedValues;
        auto savedStructType = namedValueStructType;
        auto savedRawPointee = namedValueRawPointeeType;
        auto savedVectorElem = namedValueVectorElementType;
        auto savedArraySize = namedValueArraySize;
        auto savedArrayElem = namedValueArrayElementType;
        auto savedInterfaceType = namedValueInterfaceType;
        auto savedClosureSig = namedValueClosureSignature;
        auto savedSharedType = namedValueSharedType;
        auto savedEnumType = namedValueEnumType;
        auto savedWeakType = namedValueWeakType;
        auto savedSharedScopeStack = sharedScopeStack;
        auto savedLoopSharedScopeDepth = loopSharedScopeDepth;
        auto savedOwnScopeStack = ownScopeStack;
        auto savedLoopOwnScopeDepth = loopOwnScopeDepth;
        llvm::Type* savedRetType = currentFnRetType;
        bool savedBlockTerminated = blockTerminated;

        // Real, named limitation mirroring getOrCreateMonomorphizedFunction's
        // own: NOT reentrant-safe against being triggered from within
        // ANOTHER generic function/method's own monomorphization (a
        // generic method's body calling a further generic-arg call) -
        // currentGenericSubstitution is simply reset, not saved/restored,
        // same scope cut, same reason.
        currentGenericSubstitution.clear();
        for (size_t i = 0; i < tmpl.implGenericParams.size(); ++i) {
            currentGenericSubstitution[tmpl.implGenericParams[i]] = concreteArgNames[i];
        }

        // declareFunctionSignature resolves param/return types via
        // resolveType, which consults currentGenericSubstitution - must
        // run AFTER the substitution is set up above, not before.
        declareFunctionSignature(*monoPtr);
        llvm::Function* result = compileFunction(*monoPtr);

        currentGenericSubstitution.clear();
        builder.restoreIP(savedIP);
        namedValues = savedNamedValues;
        namedValueStructType = savedStructType;
        namedValueRawPointeeType = savedRawPointee;
        namedValueVectorElementType = savedVectorElem;
        namedValueArraySize = savedArraySize;
        namedValueArrayElementType = savedArrayElem;
        namedValueInterfaceType = savedInterfaceType;
        namedValueClosureSignature = savedClosureSig;
        namedValueSharedType = savedSharedType;
        namedValueEnumType = savedEnumType;
        namedValueWeakType = savedWeakType;
        sharedScopeStack = savedSharedScopeStack;
        loopSharedScopeDepth = savedLoopSharedScopeDepth;
        ownScopeStack = savedOwnScopeStack;
        loopOwnScopeDepth = savedLoopOwnScopeDepth;
        currentFnRetType = savedRetType;
        blockTerminated = savedBlockTerminated;
        return result;
    }

    static std::string monomorphizedStructName(const std::string& baseName,
                                                 const std::vector<std::string>& concreteArgNames) {
        std::string mangled = baseName + "<";
        for (size_t i = 0; i < concreteArgNames.size(); ++i) {
            if (i) mangled += ",";
            mangled += concreteArgNames[i];
        }
        mangled += ">";
        return mangled;
    }

    // Lazily monomorphizes baseName<concreteArgNames...> the first time
    // it's actually needed (a concrete use site - a type annotation, a
    // struct-literal construction) - memoized into structTypes/
    // structFieldIndex under the mangled name, same maps every other
    // struct already lives in, so field access/method calls/sizeof all
    // work on a monomorphized instantiation with zero further special-
    // casing beyond this function existing. Substitution is a flat
    // name->name replacement on each field's declared type name - a
    // field typed exactly as a generic parameter (`value: T`) gets the
    // concrete type; anything else resolves normally. Nested generics
    // (a field typed `Vector<T>` inside `struct Box<T>`) are NOT
    // substituted - real, out-of-scope-for-v1 limitation, not silently
    // mishandled: resolveType would just resolve T as an unknown type
    // name and fall through to i64, so avoid this shape for now.
    llvm::StructType* getOrCreateMonomorphizedStruct(const std::string& baseName,
                                                       const std::vector<std::string>& concreteArgNames) {
        std::string mangled = monomorphizedStructName(baseName, concreteArgNames);
        auto existingIt = structTypes.find(mangled);
        if (existingIt != structTypes.end()) return existingIt->second;

        auto templateIt = genericStructTemplates.find(baseName);
        if (templateIt == genericStructTemplates.end()) {
            Diag() << "frust: codegen error: '" << baseName << "' is not a generic struct\n";
            return nullptr;
        }
        const StructDecl& templateDecl = *templateIt->second;
        if (templateDecl.genericParams.size() != concreteArgNames.size()) {
            Diag() << "frust: codegen error: '" << baseName << "' expects "
                       << templateDecl.genericParams.size() << " type argument(s), got "
                       << concreteArgNames.size() << "\n";
            return nullptr;
        }

        std::unordered_map<std::string, std::string> substitution;
        for (size_t i = 0; i < templateDecl.genericParams.size(); ++i) {
            substitution[templateDecl.genericParams[i]] = concreteArgNames[i];
        }

        std::vector<llvm::Type*> fieldTypes;
        auto& fieldIndex = structFieldIndex[mangled];
        auto& fieldTypeMap = structFieldTypes[mangled];
        for (size_t i = 0; i < templateDecl.fields.size(); ++i) {
            const std::string& fieldTypeName = templateDecl.fields[i].type->name;
            auto subIt = substitution.find(fieldTypeName);
            llvm::Type* fieldTy = (subIt != substitution.end())
                ? resolveTypeByName(subIt->second)
                : resolveType(templateDecl.fields[i].type);
            fieldTypes.push_back(fieldTy);
            fieldIndex[templateDecl.fields[i].name] = static_cast<int>(i);
            fieldTypeMap[templateDecl.fields[i].name] = templateDecl.fields[i].type;
        }
        llvm::StructType* structTy = llvm::StructType::create(context, fieldTypes, mangled);
        structTypes[mangled] = structTy;
        return structTy;
    }

    // Lazily monomorphizes a generic FREE FUNCTION the first time a
    // specific instantiation is actually needed (a call site with
    // explicit `::<...>` type arguments) - mirrors
    // getOrCreateMonomorphizedStruct exactly, one level up: memoized by
    // module.getFunction(mangled) instead of a separate map, since an
    // llvm::Function IS the memo. Substitution works through
    // currentGenericSubstitution (consulted by resolveType/
    // resolveStructTypeName) rather than rewriting the template's AST,
    // so declareFunctionSignature/compileFunction run completely
    // unmodified on a clone whose only real difference from the
    // template is its mangled name and an empty genericParams (so nothing
    // downstream mistakes it for still-generic).
    //
    // Deliberately NOT reentrant-safe against being triggered from
    // WITHIN another function's own body compilation (compileFunction
    // doesn't save/restore namedValues/the builder's insert point, only
    // its own coroutine-context locals) - a named, real v1 limitation:
    // every explicit-generic-arg call site in the whole program is
    // pre-scanned and monomorphized BEFORE Pass 2's regular function
    // bodies compile (see compileProgram's new step), specifically so
    // this is never called mid-compilation of anything else. A generic
    // function's OWN body calling ANOTHER explicit-generic-arg function
    // therefore isn't supported yet - compileCall's dispatch will
    // report a clear "not found" error rather than silently corrupting
    // whichever function was mid-compilation when it happened.
    llvm::Function* getOrCreateMonomorphizedFunction(const std::string& baseName,
                                                       const std::vector<std::string>& concreteArgNames) {
        std::string mangled = monomorphizedStructName(baseName, concreteArgNames); // same "Name<a,b>" mangling shape
        if (llvm::Function* existing = module.getFunction(mangled)) return existing;

        auto templateIt = genericFunctionTemplates.find(baseName);
        if (templateIt == genericFunctionTemplates.end()) {
            Diag() << "frust: codegen error: '" << baseName << "' is not a generic function\n";
            return nullptr;
        }
        const FunctionDecl& templateDecl = *templateIt->second;
        if (templateDecl.genericParams.size() != concreteArgNames.size()) {
            Diag() << "frust: codegen error: '" << baseName << "' expects "
                       << templateDecl.genericParams.size() << " type argument(s), got "
                       << concreteArgNames.size() << "\n";
            return nullptr;
        }

        auto mono = std::make_unique<FunctionDecl>(templateDecl);
        mono->name = mangled;
        mono->genericParams.clear();
        FunctionDecl* monoPtr = mono.get();
        monomorphizedFunctionStorage.push_back(std::move(mono));

        currentGenericSubstitution.clear();
        for (size_t i = 0; i < templateDecl.genericParams.size(); ++i) {
            currentGenericSubstitution[templateDecl.genericParams[i]] = concreteArgNames[i];
        }

        declareFunctionSignature(*monoPtr);
        llvm::Function* result = compileFunction(*monoPtr);

        currentGenericSubstitution.clear();
        return result;
    }

    // Which Frust struct type (if any) a given expression statically is,
    // sourced from namedValueStructType rather than from the compiled LLVM
    // value's type (impossible under opaque pointers - see the comment on
    // namedValueStructType above). Only the handful of expr kinds that can
    // *be* a struct in v1 are covered; everything else (nested Member,
    // struct-returning Call) is deliberately out of scope for this pass and
    // returns nullopt, same as it already falls through to "unsupported".
    // A method-call expression's (`x.method(...)`) result type - shared by
    // inferStructTypeName/inferEnumTypeName below, since the logic to find
    // it is identical between them (only the final resolve call differs).
    // Was previously not handled AT ALL by either (a real, pre-existing
    // gap for ordinary non-generic methods too, not new here - found
    // while wiring up generic-impl-methods, closed for both at once): a
    // method's return type is looked up via `methods` if it's already a
    // real compiled function, or via genericMethodTemplates with a
    // temporarily-established substitution (mirroring the explicit-
    // generic-arg Call branch just above/below - same proven pattern,
    // not a new mechanism) if it's a not-yet-monomorphized generic method.
    std::optional<std::string> inferMethodCallResultType(const Expr* expr, bool wantEnum) {
        if (!expr || expr->kind != ExprKind::Call || !expr->lhs || expr->lhs->kind != ExprKind::Member) return std::nullopt;
        const Expr& member = *expr->lhs;
        auto receiverType = inferStructTypeName(member.lhs);
        if (!receiverType) receiverType = inferEnumTypeName(member.lhs);
        if (!receiverType) return std::nullopt;

        // A monomorphized receiver's method - even one ALREADY compiled
        // (methods[mangled] would already have an entry) - must go
        // through the substitution-aware genericMethodTemplates path
        // here, not the plain methods[] lookup below: getOrCreateMonomorphizedMethod's
        // clone is a SHALLOW copy of its template, so methodDecl->returnType
        // still points at the template's own shared, UNSUBSTITUTED
        // TypeExpr (e.g. "Box<T>", not "Box<i64>") - resolving that
        // directly, outside a substitution window, is exactly the bug
        // getOrCreateMonomorphizedMethod's own arg-coercion fix already
        // had to work around once (see compileMethodCall's own comment).
        std::string base;
        std::vector<std::string> concreteArgs;
        if (splitMonomorphizedName(*receiverType, base, concreteArgs)) {
            auto tmplIt = genericMethodTemplates.find(mangleMethodName(base, member.text));
            if (tmplIt != genericMethodTemplates.end() && tmplIt->second.implGenericParams.size() == concreteArgs.size()) {
                auto saved = currentGenericSubstitution;
                currentGenericSubstitution.clear();
                for (size_t i = 0; i < concreteArgs.size(); ++i) currentGenericSubstitution[tmplIt->second.implGenericParams[i]] = concreteArgs[i];
                auto result = wantEnum ? resolveEnumTypeName(tmplIt->second.method->returnType) : resolveStructTypeName(tmplIt->second.method->returnType);
                currentGenericSubstitution = saved;
                return result;
            }
        }

        // Not a generic-impl method (or no template found) - an ordinary
        // non-generic method's already-declared, never-substituted
        // returnType is safe to resolve directly.
        std::string mangled = mangleMethodName(*receiverType, member.text);
        auto methodIt = methods.find(mangled);
        if (methodIt != methods.end()) {
            return wantEnum ? resolveEnumTypeName(methodIt->second->returnType) : resolveStructTypeName(methodIt->second->returnType);
        }
        return std::nullopt;
    }

    std::optional<std::string> inferStructTypeName(const Expr* expr) {
        if (!expr) return std::nullopt;
        if (expr->kind == ExprKind::Identifier) {
            auto it = namedValueStructType.find(expr->text);
            if (it != namedValueStructType.end()) return it->second;
            return std::nullopt;
        }
        if (expr->kind == ExprKind::StructLiteral) {
            if (expr->pathSegments.empty()) return std::nullopt;
            return expr->pathSegments.front();
        }
        if (expr->kind == ExprKind::Member) {
            auto baseType = inferStructTypeName(expr->lhs);
            if (!baseType) return std::nullopt;
            auto structIt = structFieldTypes.find(*baseType);
            if (structIt == structFieldTypes.end()) return std::nullopt;
            auto fieldIt = structIt->second.find(expr->text);
            if (fieldIt == structIt->second.end()) return std::nullopt;
            return resolveStructTypeName(fieldIt->second);
        }
        if (expr->kind == ExprKind::SmartPtrNew && expr->smartPtrKind != SmartPtrKind::Weak) {
            // `own Foo { ... }` / `raw Foo { ... }` - same struct identity
            // as the literal it wraps, just heap-allocated instead of
            // stack (compileHeapStructLiteral). Let/call-site coercion
            // and method dispatch shouldn't care which allocation
            // strategy produced the pointer. `weak` is deliberately
            // EXCLUDED here (LANGUAGE_GAPS.md #7) - a weak reference is
            // NOT a directly-struct-accessible value (that's the entire
            // safety point of it existing - the payload might already be
            // freed), so it must never be treated as an ordinary struct
            // type by inferStructTypeName/field access/method dispatch;
            // only `.upgrade()` (namedValueWeakType, compileWeakMethodCall)
            // is ever allowed to reach the payload.
            return inferStructTypeName(expr->lhs);
        }
        if (expr->kind == ExprKind::Call && expr->lhs && !expr->lhs->explicitGenericArgs.empty()) {
            // An explicit-generic-arg call (`Result::ok::<i64,String>(v)`)
            // whose declared return type names a (possibly generic)
            // struct - LANGUAGE_GAPS.md #4/#5. Builds the substitution
            // from THIS call site's own explicit args and resolves the
            // template's return type through it directly, rather than
            // relying on currentGenericSubstitution (which isn't active
            // here - this runs while compiling the CALLER's body, long
            // after the callee's own monomorphization already finished
            // and reset it).
            std::string targetName;
            if (expr->lhs->kind == ExprKind::Identifier) {
                targetName = expr->lhs->text;
            } else if (expr->lhs->kind == ExprKind::Path) {
                targetName = expr->lhs->pathSegments.front();
                for (size_t i = 1; i < expr->lhs->pathSegments.size(); ++i) targetName += "::" + expr->lhs->pathSegments[i];
            }
            auto templateIt = genericFunctionTemplates.find(targetName);
            if (templateIt != genericFunctionTemplates.end()
                && templateIt->second->genericParams.size() == expr->lhs->explicitGenericArgs.size()) {
                auto savedSubstitution = currentGenericSubstitution;
                currentGenericSubstitution.clear();
                for (size_t i = 0; i < templateIt->second->genericParams.size(); ++i) {
                    auto& arg = expr->lhs->explicitGenericArgs[i];
                    if (!arg.isIntConst && arg.type) {
                        currentGenericSubstitution[templateIt->second->genericParams[i]] = arg.type->name;
                    }
                }
                auto result = resolveStructTypeName(templateIt->second->returnType);
                currentGenericSubstitution = savedSubstitution;
                return result;
            }
        }
        if (expr->kind == ExprKind::Call && expr->lhs && (expr->lhs->kind == ExprKind::Identifier || expr->lhs->kind == ExprKind::Path)) {
            std::string targetName;
            if (expr->lhs->kind == ExprKind::Identifier) {
                targetName = expr->lhs->text;
            } else {
                targetName = expr->lhs->pathSegments.front();
                for (size_t i = 1; i < expr->lhs->pathSegments.size(); ++i) targetName += "::" + expr->lhs->pathSegments[i];
            }
            auto it = functionDeclsByName.find(targetName);
            if (it != functionDeclsByName.end()
                && !(it->second->returnType && it->second->returnType->ptrKind == SmartPtrKind::Weak)) {
                return resolveStructTypeName(it->second->returnType);
            }
        }
        if (auto methodResult = inferMethodCallResultType(expr, false)) return methodResult;
        return std::nullopt;
    }

    // Which Frust struct type (if any) a given expression is a WEAK
    // reference TO - LANGUAGE_GAPS.md #7's remaining piece. Deliberately
    // narrow, matching this feature's own overall scope: only a plain
    // identifier already tracked in namedValueWeakType, or a call to a
    // free function whose DECLARED return type is `weak T` (the one way
    // this pass lets a weak reference cross a function boundary - own/
    // shared already do the equivalent via resolveStructTypeName on a
    // plain free-function's return type; this mirrors that exactly, one
    // level narrower). No block-tail-value propagation, no method-call
    // results, no reassignment tracking - a real, named scope cut, same
    // spirit as every other "minimal but real" cut in this file.
    std::optional<std::string> inferWeakTypeName(const Expr* expr) {
        if (!expr) return std::nullopt;
        if (expr->kind == ExprKind::Identifier) {
            auto it = namedValueWeakType.find(expr->text);
            if (it != namedValueWeakType.end()) return it->second;
            return std::nullopt;
        }
        if (expr->kind == ExprKind::SmartPtrNew && expr->smartPtrKind == SmartPtrKind::Weak) {
            // `weak existing_var` itself - the wrapped expression must
            // already be a live shared-typed struct value.
            return inferStructTypeName(expr->lhs);
        }
        if (expr->kind == ExprKind::Call && expr->lhs && (expr->lhs->kind == ExprKind::Identifier || expr->lhs->kind == ExprKind::Path)) {
            std::string targetName;
            if (expr->lhs->kind == ExprKind::Identifier) {
                targetName = expr->lhs->text;
            } else {
                targetName = expr->lhs->pathSegments.front();
                for (size_t i = 1; i < expr->lhs->pathSegments.size(); ++i) targetName += "::" + expr->lhs->pathSegments[i];
            }
            auto it = functionDeclsByName.find(targetName);
            if (it != functionDeclsByName.end() && it->second->returnType
                && it->second->returnType->ptrKind == SmartPtrKind::Weak) {
                return it->second->returnType->name;
            }
        }
        return std::nullopt;
    }

    // Which Frust enum type (if any) a given expression statically is -
    // the enum-typed sibling of inferStructTypeName, same "opaque pointer
    // erases identity" reasoning and same scope (Identifier, and a Call
    // whose target's declared return type names an enum - covers a
    // variant constructor call like `Shape::Circle(3.0)` or a generic one
    // like `Option::some::<i64>(5)`, both via the SAME functionDeclsByName/
    // explicit-generic-args handling inferStructTypeName's Call branches
    // already establish).
    std::optional<std::string> inferEnumTypeName(const Expr* expr) {
        if (!expr) return std::nullopt;
        if (expr->kind == ExprKind::Identifier) {
            auto it = namedValueEnumType.find(expr->text);
            if (it != namedValueEnumType.end()) return it->second;
            return std::nullopt;
        }
        // A bare no-payload variant reference (`Piece::King`, ExprKind::Path,
        // no call syntax) - same case compileExpr's own Path handling
        // special-cases for construction (see that comment for why).
        if (expr->kind == ExprKind::Path && expr->pathSegments.size() == 2) {
            auto variantMapIt = enumVariantIndex.find(expr->pathSegments[0]);
            if (variantMapIt != enumVariantIndex.end() && variantMapIt->second.count(expr->pathSegments[1])) {
                return expr->pathSegments[0];
            }
        }
        // A struct field typed as an enum (`match (h.mode)`) - the field's
        // declared type, found the same way inferStructTypeName's own
        // Member case finds a struct-typed field (FRUST_LANG_SPEC.md 5.2:
        // structs hold enums).
        if (expr->kind == ExprKind::Member) {
            auto baseType = inferStructTypeName(expr->lhs);
            if (!baseType) return std::nullopt;
            auto structIt = structFieldTypes.find(*baseType);
            if (structIt == structFieldTypes.end()) return std::nullopt;
            auto fieldIt = structIt->second.find(expr->text);
            if (fieldIt == structIt->second.end()) return std::nullopt;
            return resolveEnumTypeName(fieldIt->second);
        }
        if (expr->kind != ExprKind::Call || !expr->lhs) return std::nullopt;

        // `w.upgrade()` (LANGUAGE_GAPS.md #7) - special-cased the same
        // way Vector<T>'s .get()/.push() are (not a real registered
        // method, so it never reaches functionDeclsByName/methods below
        // at all), and a weak-bound name is deliberately NOT struct/enum-
        // tracked itself (namedValueWeakType's own header comment) - the
        // ordinary receiver-type lookup this function otherwise relies
        // on can never find it, so it's checked directly here instead.
        // Its result type is always Option<targetType>, monomorphized
        // (and thus confirmed to exist) the same way .upgrade()'s own
        // codegen (compileWeakMethodCall) does.
        if (expr->lhs->kind == ExprKind::Member && expr->lhs->text == "upgrade"
            && expr->lhs->lhs->kind == ExprKind::Identifier) {
            auto weakIt = namedValueWeakType.find(expr->lhs->lhs->text);
            if (weakIt != namedValueWeakType.end() && getOrCreateMonomorphizedEnum("Option", {weakIt->second})) {
                return monomorphizedStructName("Option", {weakIt->second});
            }
        }

        std::string targetName;
        if (expr->lhs->kind == ExprKind::Identifier) {
            targetName = expr->lhs->text;
        } else if (expr->lhs->kind == ExprKind::Path) {
            targetName = expr->lhs->pathSegments.front();
            for (size_t i = 1; i < expr->lhs->pathSegments.size(); ++i) targetName += "::" + expr->lhs->pathSegments[i];
        }

        if (!expr->lhs->explicitGenericArgs.empty()) {
            auto templateIt = genericFunctionTemplates.find(targetName);
            if (templateIt != genericFunctionTemplates.end()
                && templateIt->second->genericParams.size() == expr->lhs->explicitGenericArgs.size()) {
                auto savedSubstitution = currentGenericSubstitution;
                currentGenericSubstitution.clear();
                for (size_t i = 0; i < templateIt->second->genericParams.size(); ++i) {
                    auto& arg = expr->lhs->explicitGenericArgs[i];
                    if (!arg.isIntConst && arg.type) {
                        currentGenericSubstitution[templateIt->second->genericParams[i]] = arg.type->name;
                    }
                }
                auto result = resolveEnumTypeName(templateIt->second->returnType);
                currentGenericSubstitution = savedSubstitution;
                return result;
            }
        }
        auto it = functionDeclsByName.find(targetName);
        if (it != functionDeclsByName.end()) return resolveEnumTypeName(it->second->returnType);
        if (auto methodResult = inferMethodCallResultType(expr, true)) return methodResult;
        return std::nullopt;
    }

    // Whether an expression's value already holds a strong `shared`
    // reference (LANGUAGE_GAPS.md #7) - not a type name (namedValueStructType
    // already tracks that, since a shared value's payload pointer is an
    // ordinary struct pointer), just a yes/no for the Let branch and the
    // Block-tail/Return skip-logic to decide whether this name needs
    // eventual dropping. Deliberately narrower than inferStructTypeName:
    // no Call-result case (LANGUAGE_GAPS.md #7's own named scope cut -
    // a shared value returned from another function is untracked, a
    // safe leak rather than an attempted double-drop).
    bool inferSharedTypeName(const Expr* expr) {
        if (!expr) return false;
        if (expr->kind == ExprKind::Identifier) return namedValueSharedType.count(expr->text) > 0;
        if (expr->kind == ExprKind::SmartPtrNew) return expr->smartPtrKind == SmartPtrKind::Shared;
        return false;
    }

    // Which pointee type (if any) a `raw* T`-typed expression statically
    // has, sourced from namedValueRawPointeeType - same "opaque pointer
    // erases identity" reasoning as inferStructTypeName, one level
    // simpler: only a plain named variable/param is covered in v1
    // (LANGUAGE_GAPS.md #1). To dereference the result of pointer
    // arithmetic (`ptr + n`), bind it to an explicitly `raw* T`-typed
    // `let` first - the same "anchor the type via a named binding"
    // convention inferStructTypeName already establishes for structs.
    std::optional<std::string> inferRawPointeeTypeName(const Expr* expr) {
        if (!expr) return std::nullopt;
        if (expr->kind == ExprKind::Identifier) {
            auto it = namedValueRawPointeeType.find(expr->text);
            if (it != namedValueRawPointeeType.end()) return it->second;
        }
        return std::nullopt;
    }

    // Builds a minimal, non-arena TypeExpr from just a plain type name -
    // TypeExpr has no arena-required constructor (a plain struct), so
    // this is safe to stack-allocate. Lets namedValueRawPointeeType's
    // stored strings (i64, a struct name, ...) go through the SAME
    // resolveType() every other type name in this file resolves
    // through, rather than a second, parallel name-to-llvm::Type switch
    // that could silently drift out of sync with resolveType's.
    llvm::Type* resolveTypeByName(const std::string& name) {
        TypeExpr t;
        t.name = name;
        return resolveType(&t);
    }

    llvm::Type* resolveType(const TypeExpr* type, int depth = 0) {
        if (!type) return llvm::Type::getInt64Ty(context); // untyped => default i64

        if (depth > 16) {
            Diag() << "frust: codegen error: type alias cycle involving '" << type->name << "'\n";
            return llvm::Type::getInt64Ty(context);
        }

        // Generic function type-parameter substitution (LANGUAGE_GAPS.md
        // #4's remaining piece) - active only while
        // getOrCreateMonomorphizedFunction is compiling one specific
        // instantiation's signature/body (empty otherwise, so this is a
        // no-op for every ordinary type). storage must outlive this
        // whole call - it does, since the recursive resolveType call
        // below runs and returns before this stack frame's storage is
        // destroyed.
        if (!currentGenericSubstitution.empty()) {
            std::vector<std::unique_ptr<TypeExpr>> storage;
            const TypeExpr* substituted = substituteGenericType(type, storage);
            if (substituted != type) return resolveType(substituted, depth + 1);
        }

        // `raw* T` is always a pointer, regardless of what T names -
        // LANGUAGE_GAPS.md #1. Checked before alias resolution and
        // everything else below: this was a real, pre-existing gap -
        // resolveType previously ignored isRawPointer entirely and
        // resolved `raw* i64` to plain i64 (the pointee's VALUE type,
        // via the primitive-name check below), not a pointer. Found
        // while building this pass's deref/pointer-arithmetic support,
        // which needs a raw*-typed value to actually BE an LLVM pointer
        // for CreateGEP/CreateLoad/CreateStore to work at all.
        if (type->isRawPointer) return llvm::PointerType::getUnqual(context);

        auto aliasIt = typeAliases.find(type->name);
        if (aliasIt != typeAliases.end()) return resolveType(aliasIt->second, depth + 1);

        const std::string& n = type->name;
        if (n == "i8" || n == "u8")   return llvm::Type::getInt8Ty(context);
        if (n == "i16" || n == "u16") return llvm::Type::getInt16Ty(context);
        if (n == "i32" || n == "u32") return llvm::Type::getInt32Ty(context);
        if (n == "i64" || n == "u64" || n == "usize" || n == "isize") return llvm::Type::getInt64Ty(context);
        if (n == "f32") return llvm::Type::getFloatTy(context);
        if (n == "f64") return llvm::Type::getDoubleTy(context);
        if (n == "bool") return llvm::Type::getInt1Ty(context);
        if (n == "String") return llvm::PointerType::getUnqual(context); // null-terminated i8*, matching FRUST_LANG_SPEC.md's `effect Log(msg: String)`
        // Opaque handle to a runtime-constructed AST node (FRUST_LANG_SPEC.md
        // 1.1's `quote`/`unquote`/`build_time`) - see buildQuoteTree below.
        // Under the hood it's just a frust::Expr* built live by the
        // frust_ast_* runtime functions, but Frust code never dereferences
        // it directly, so an opaque pointer is all callers need.
        if (n == "ASTExpr") return llvm::PointerType::getUnqual(context);

        // Vec<N> - a fixed-size, compile-time-N f32 vector (linear algebra,
        // not the unimplemented growable-collection `Vector<T>` from the
        // spec doc - deliberately different name to avoid confusion).
        // Represented as a genuine LLVM vector type, not a pointer - unlike
        // structs/String, a Vec<N> value's own LLVM type is directly
        // inspectable via getType()->isVectorTy() even under opaque
        // pointers (opaque pointers only erase pointee info for pointers;
        // a vector type isn't a pointer at all), so no namedValueStructType-
        // style side table is needed for it.
        if (n == "Vec" && type->genericArgs.size() == 1 && type->genericArgs[0].isIntConst) {
            int64_t count = type->genericArgs[0].intConst;
            if (count <= 0) {
                Diag() << "frust: codegen error: Vec<" << count << "> - size must be a positive integer\n";
                return llvm::Type::getInt64Ty(context);
            }
            return llvm::FixedVectorType::get(llvm::Type::getFloatTy(context), static_cast<unsigned>(count));
        }

        // Array<N> (sugar for Array<i64, N>) or Array<T, N> - a fixed-
        // capacity, heap-allocated T[N] buffer with NO push/grow path at
        // all (unlike Vector<T>) and bounds checks on BOTH read and write
        // (unlike Vec<N>, which only checks a literal index at compile
        // time). Purpose-built for real-time-safe code: one malloc at
        // construction, never again -- see namedValueArraySize/
        // namedValueArrayElementType's own comments. Represented as a bare
        // pointer, not a header struct, because N is baked into the type
        // and never needs a runtime length field to check against.
        if (n == "Array" && type->genericArgs.size() == 1 && type->genericArgs[0].isIntConst) {
            return llvm::PointerType::getUnqual(context);
        }
        if (n == "Array" && type->genericArgs.size() == 2
            && !type->genericArgs[0].isIntConst && type->genericArgs[0].type
            && type->genericArgs[1].isIntConst) {
            return llvm::PointerType::getUnqual(context);
        }

        // Vector<T> - a pointer to the shared { data, length, capacity } header (see vectorHeaderType). Resolving it here
        // lets a Vector cross an `extern fn` boundary, so a host can read its length and elements directly.
        if (n == "Vector" && type->genericArgs.size() == 1 && !type->genericArgs[0].isIntConst && type->genericArgs[0].type)
            return llvm::PointerType::getUnqual(context);

        auto structIt = structTypes.find(n);
        if (structIt != structTypes.end()) return llvm::PointerType::getUnqual(context); // structs are always passed/held by pointer

        // Generic struct instantiation (`Box<i64>`, `Result<i64,String>`)
        // - LANGUAGE_GAPS.md #4. A generic struct's bare name is never
        // in structTypes directly (see indexStructs) - only its
        // monomorphized instantiations are, memoized here on first use.
        if (genericStructTemplates.count(n) && !type->genericArgs.empty()) {
            std::vector<std::string> concreteArgNames;
            bool allTypeArgs = true;
            for (auto& arg : type->genericArgs) {
                if (arg.isIntConst || !arg.type) { allTypeArgs = false; break; }
                concreteArgNames.push_back(arg.type->name);
            }
            if (allTypeArgs && getOrCreateMonomorphizedStruct(n, concreteArgNames)) {
                return llvm::PointerType::getUnqual(context); // structs are always pointer-represented
            }
        }

        // `enum Shape { ... }` - LANGUAGE_GAPS.md's algebraic-data-types
        // work. Pointer-represented, same convention as structs above -
        // see enumVariantIndex/enumVariantPayloadType's own header comment
        // for the actual malloc'd { tag, payload } shape.
        if (enumVariantIndex.count(n)) return llvm::PointerType::getUnqual(context);

        if (genericEnumTemplates.count(n) && !type->genericArgs.empty()) {
            std::vector<std::string> concreteArgNames;
            bool allTypeArgs = true;
            for (auto& arg : type->genericArgs) {
                if (arg.isIntConst || !arg.type) { allTypeArgs = false; break; }
                concreteArgNames.push_back(arg.type->name);
            }
            if (allTypeArgs && getOrCreateMonomorphizedEnum(n, concreteArgNames)) {
                return llvm::PointerType::getUnqual(context);
            }
        }

        // A declared `interface Name { ... }` - values of this type are a
        // fat pointer { data, vtable }, not a plain struct pointer (see
        // buildVtable/compileMethodCall's interface-dispatch branch).
        if (interfaceDecls.count(n)) return fatPointerType();

        Diag() << "frust: codegen error: unknown type '" << n << "'\n";
        hadCodegenError = true;
        return llvm::Type::getInt64Ty(context);
    }

    // Same alias-following as resolveType, but answers "is this a struct,
    // and if so which one" instead of producing an llvm::Type - needed
    // because, once resolved to a pointer, that question can no longer be
    // answered from the LLVM type alone (opaque pointers - see
    // namedValueStructType's declaration).
    std::optional<std::string> resolveStructTypeName(const TypeExpr* type, int depth = 0) {
        if (!type || depth > 16) return std::nullopt;

        // Same generic-substitution reasoning as resolveType's own -
        // see that function's comment.
        if (!currentGenericSubstitution.empty()) {
            std::vector<std::unique_ptr<TypeExpr>> storage;
            const TypeExpr* substituted = substituteGenericType(type, storage);
            if (substituted != type) return resolveStructTypeName(substituted, depth + 1);
        }

        auto aliasIt = typeAliases.find(type->name);
        if (aliasIt != typeAliases.end()) return resolveStructTypeName(aliasIt->second, depth + 1);
        if (structTypes.count(type->name)) return type->name;
        // Generic struct instantiation (LANGUAGE_GAPS.md #4) - a
        // function's declared return type of `Result<i64, String>`
        // never appears in structTypes under its bare name ("Result"
        // alone was never eagerly registered - see indexStructs). Real
        // gap, found before it could bite: without this, a call whose
        // return type is a generic struct (e.g. `let r: Result<i64,
        // String> = safe_divide(10, 2);`) would fail to be recognized
        // as a struct at all via inferStructTypeName's Call branch,
        // silently breaking field access on the result. Monomorphize
        // (idempotent, memoized) and return the mangled name, same as
        // resolveType's own generic-struct branch.
        if (genericStructTemplates.count(type->name) && !type->genericArgs.empty()) {
            std::vector<std::string> concreteArgNames;
            for (auto& arg : type->genericArgs) {
                if (arg.isIntConst || !arg.type) return std::nullopt;
                concreteArgNames.push_back(arg.type->name);
            }
            if (getOrCreateMonomorphizedStruct(type->name, concreteArgNames)) {
                return monomorphizedStructName(type->name, concreteArgNames);
            }
        }
        return std::nullopt;
    }

    // Same alias-following/generic-monomorphizing shape as
    // resolveStructTypeName, for enum names instead (LANGUAGE_GAPS.md's
    // algebraic-data-types work).
    std::optional<std::string> resolveEnumTypeName(const TypeExpr* type, int depth = 0) {
        if (!type || depth > 16) return std::nullopt;
        if (!currentGenericSubstitution.empty()) {
            std::vector<std::unique_ptr<TypeExpr>> storage;
            const TypeExpr* substituted = substituteGenericType(type, storage);
            if (substituted != type) return resolveEnumTypeName(substituted, depth + 1);
        }
        auto aliasIt = typeAliases.find(type->name);
        if (aliasIt != typeAliases.end()) return resolveEnumTypeName(aliasIt->second, depth + 1);
        if (enumVariantIndex.count(type->name)) return type->name;
        if (genericEnumTemplates.count(type->name) && !type->genericArgs.empty()) {
            std::vector<std::string> concreteArgNames;
            for (auto& arg : type->genericArgs) {
                if (arg.isIntConst || !arg.type) return std::nullopt;
                concreteArgNames.push_back(arg.type->name);
            }
            if (getOrCreateMonomorphizedEnum(type->name, concreteArgNames)) {
                return monomorphizedStructName(type->name, concreteArgNames);
            }
        }
        return std::nullopt;
    }

    // Same alias-following as resolveStructTypeName, but for interface
    // names instead of struct names.
    std::optional<std::string> resolveInterfaceName(const TypeExpr* type, int depth = 0) {
        if (!type || depth > 16) return std::nullopt;
        auto aliasIt = typeAliases.find(type->name);
        if (aliasIt != typeAliases.end()) return resolveInterfaceName(aliasIt->second, depth + 1);
        if (interfaceDecls.count(type->name)) return type->name;
        return std::nullopt;
    }

    // Coerces `value` to `target` when they merely differ in numeric kind/
    // width (the only implicit conversion codegen does, in the absence of a
    // real type checker). Returns value unchanged if already matching or if
    // no sensible coercion applies.
    llvm::Value* coerceToType(llvm::Value* value, llvm::Type* target) {
        if (value->getType() == target) return value;
        if (target->isFloatingPointTy() && value->getType()->isIntegerTy())
            return builder.CreateSIToFP(value, target);
        if (target->isFloatingPointTy() && value->getType()->isFloatingPointTy())
            return builder.CreateFPCast(value, target);
        if (target->isIntegerTy() && value->getType()->isIntegerTy())
            return builder.CreateIntCast(value, target, /*isSigned=*/true);
        // Was missing entirely - a float value coerced toward an integer
        // target (e.g. `let x: i64 = <f64 expr>;`) fell through to
        // `return value` completely unconverted, silently leaving a
        // float-typed value where an integer was declared. Usually
        // invisible until the mismatched value reaches a strict boundary
        // (a function's declared return type), where LLVM's IR verifier
        // finally rejects it outright - confirmed directly with `let
        // as_i64: i64 = <f64 result>; as_i64` as a function's tail
        // expression.
        if (target->isIntegerTy() && value->getType()->isFloatingPointTy())
            return builder.CreateFPToSI(value, target);
        return value;
    }

    // Refinement types (`i32[!= 0]`, `f32[-1.0..1.0]`) were parsed into
    // RefinementInfo on TypeExpr and then never looked at anywhere in
    // codegen - FRUST_LANG_SPEC.md's explicit claim ("Guaranteed
    // zero-panic compile-time safety") was not backed by anything. Real
    // fix, scoped honestly: this is RUNTIME enforcement (a check emitted
    // at each refined parameter's function entry, panicking on
    // violation), not a compile-time proof that a violation can never
    // occur - true compile-time proof needs real value-range analysis
    // across the whole call graph, a much bigger project. Runtime
    // enforcement still delivers the spec's actual promise (divide-by-
    // zero genuinely cannot happen - the program stops first), just
    // caught at the call site rather than proven impossible ahead of
    // time.
    //
    // A `type NonZeroI32 = i32[!= 0]` alias attaches the refinement to
    // the ALIAS TARGET's TypeExpr, not to every use site's own TypeExpr
    // (`denominator: NonZeroI32` carries no refinement info directly) -
    // this walks the same alias chain resolveType() does to find it.
    const TypeExpr* resolveRefinementType(const TypeExpr* type, int depth = 0) {
        if (!type || depth > 16) return nullptr;
        if (type->refinementKind != RefinementKind::None) return type;
        auto aliasIt = typeAliases.find(type->name);
        if (aliasIt != typeAliases.end()) return resolveRefinementType(aliasIt->second, depth + 1);
        return nullptr;
    }

    void emitRefinementCheck(llvm::Value* paramVal, const TypeExpr* refType, const std::string& paramName, llvm::Function* llvmFn) {
        bool isFloat = paramVal->getType()->isFloatingPointTy();

        llvm::Value* violated = nullptr;
        std::string reason;
        if (refType->refinementKind == RefinementKind::Range) {
            llvm::Value* low = isFloat ? (llvm::Value*)llvm::ConstantFP::get(paramVal->getType(), refType->refLow)
                                        : (llvm::Value*)llvm::ConstantInt::get(paramVal->getType(), static_cast<int64_t>(refType->refLow), true);
            llvm::Value* high = isFloat ? (llvm::Value*)llvm::ConstantFP::get(paramVal->getType(), refType->refHigh)
                                         : (llvm::Value*)llvm::ConstantInt::get(paramVal->getType(), static_cast<int64_t>(refType->refHigh), true);
            llvm::Value* tooLow = isFloat ? builder.CreateFCmpOLT(paramVal, low) : builder.CreateICmpSLT(paramVal, low);
            llvm::Value* tooHigh = isFloat ? builder.CreateFCmpOGT(paramVal, high) : builder.CreateICmpSGT(paramVal, high);
            violated = builder.CreateOr(tooLow, tooHigh);
            reason = "refinement violated: '" + paramName + "' out of range [" + std::to_string(refType->refLow) + ".." + std::to_string(refType->refHigh) + "]";
        } else if (refType->refinementKind == RefinementKind::Compare) {
            llvm::Value* threshold = isFloat ? (llvm::Value*)llvm::ConstantFP::get(paramVal->getType(), refType->refCmpValue)
                                              : (llvm::Value*)llvm::ConstantInt::get(paramVal->getType(), static_cast<int64_t>(refType->refCmpValue), true);
            // Violation is the NEGATION of the required predicate - e.g.
            // `i32[!= 0]` requires val != 0, so it's violated exactly
            // when val == 0.
            switch (refType->refCmpOp) {
                case CompareOp::Eq:  violated = isFloat ? builder.CreateFCmpONE(paramVal, threshold) : builder.CreateICmpNE(paramVal, threshold); break;
                case CompareOp::Neq: violated = isFloat ? builder.CreateFCmpOEQ(paramVal, threshold) : builder.CreateICmpEQ(paramVal, threshold); break;
                case CompareOp::Lt:  violated = isFloat ? builder.CreateFCmpOGE(paramVal, threshold) : builder.CreateICmpSGE(paramVal, threshold); break;
                case CompareOp::Le:  violated = isFloat ? builder.CreateFCmpOGT(paramVal, threshold) : builder.CreateICmpSGT(paramVal, threshold); break;
                case CompareOp::Gt:  violated = isFloat ? builder.CreateFCmpOLE(paramVal, threshold) : builder.CreateICmpSLE(paramVal, threshold); break;
                case CompareOp::Ge:  violated = isFloat ? builder.CreateFCmpOLT(paramVal, threshold) : builder.CreateICmpSLT(paramVal, threshold); break;
            }
            reason = "refinement violated: '" + paramName + "' failed its value predicate";
        } else {
            return; // RefinementKind::None - nothing to check
        }

        llvm::BasicBlock* panicBB = llvm::BasicBlock::Create(context, "refinement_panic_" + paramName, llvmFn);
        llvm::BasicBlock* okBB = llvm::BasicBlock::Create(context, "refinement_ok_" + paramName, llvmFn);
        builder.CreateCondBr(violated, panicBB, okBB);

        builder.SetInsertPoint(panicBB);
        llvm::FunctionCallee printFn = module.getOrInsertFunction("frust_print_str",
            llvm::FunctionType::get(llvm::Type::getVoidTy(context), {llvm::PointerType::getUnqual(context)}, false));
        llvm::Constant* msgConst = llvm::ConstantDataArray::getString(context, reason);
        auto* msgGlobal = new llvm::GlobalVariable(module, msgConst->getType(), true, llvm::GlobalValue::PrivateLinkage, msgConst, ".refinement_msg");
        builder.CreateCall(printFn, {msgGlobal});
        // exit(1), not abort(): abort() under the Windows Debug CRT pops
        // an interactive "Debug Error" Abort/Retry/Ignore dialog instead
        // of terminating the process - confirmed by hand (the JIT-run
        // process hung indefinitely on a real violation until killed).
        // exit() terminates immediately with no dialog, on every
        // platform this targets.
        llvm::FunctionCallee exitFn = module.getOrInsertFunction("exit", llvm::FunctionType::get(llvm::Type::getVoidTy(context), {llvm::Type::getInt32Ty(context)}, false));
        builder.CreateCall(exitFn, {llvm::ConstantInt::get(llvm::Type::getInt32Ty(context), 1)});
        builder.CreateUnreachable();

        builder.SetInsertPoint(okBB);
    }

    // Live AST metaprogramming (FRUST_LANG_SPEC.md 1.1: `quote`/`unquote`/
    // `build_time`) - had zero codegen before this. Rather than a separate
    // compile-time interpreter, this compiles `quote { ... }` into REAL
    // runtime code: when the surrounding function is actually CALLED, it
    // builds a genuine AST node tree on the spot (via the frust_ast_*
    // runtime functions in Main.cpp), using whatever real values are live
    // at that call - `unquote(expr)` compiles `expr` the ordinary way and
    // splices its real runtime value in as a literal node. The result is
    // an opaque ASTExpr handle a program can hand to frust_jit_eval_f32 to
    // compile-and-run it immediately, live, no rebuild. Deliberately
    // scoped to what the spec's own polynomial example needs - literals,
    // a free identifier (a parameter reference like `x`), binary/unary
    // ops, and unquote; anything else inside a quote block is a named
    // compile error, not a silent miscompile.
    llvm::Value* buildQuoteTree(const Expr* node) {
        if (!node) {
            Diag() << "frust: codegen error: empty quote block\n";
            return nullptr;
        }

        llvm::Type* ptrTy = llvm::PointerType::getUnqual(context);

        switch (node->kind) {
            case ExprKind::Block: {
                if (node->statements.empty()) {
                    Diag() << "frust: codegen error: quote { } has no template expression\n";
                    return nullptr;
                }
                return buildQuoteTree(node->statements.back());
            }

            case ExprKind::IntLiteral:
            case ExprKind::FloatLiteral: {
                double v = (node->kind == ExprKind::IntLiteral) ? static_cast<double>(node->intValue) : node->floatValue;
                llvm::FunctionCallee fn = module.getOrInsertFunction("frust_ast_lit_f64",
                    llvm::FunctionType::get(ptrTy, {llvm::Type::getDoubleTy(context)}, false));
                return builder.CreateCall(fn, {llvm::ConstantFP::get(llvm::Type::getDoubleTy(context), v)});
            }

            case ExprKind::Identifier: {
                llvm::FunctionCallee fn = module.getOrInsertFunction("frust_ast_param",
                    llvm::FunctionType::get(ptrTy, {ptrTy}, false));
                llvm::Constant* nameConst = llvm::ConstantDataArray::getString(context, node->text);
                auto* nameGlobal = new llvm::GlobalVariable(module, nameConst->getType(), true, llvm::GlobalValue::PrivateLinkage, nameConst, ".quote_param_name");
                return builder.CreateCall(fn, {nameGlobal});
            }

            case ExprKind::Binary: {
                llvm::Value* lhs = buildQuoteTree(node->lhs);
                llvm::Value* rhs = buildQuoteTree(node->rhs);
                if (!lhs || !rhs) return nullptr;
                llvm::FunctionCallee fn = module.getOrInsertFunction("frust_ast_binary",
                    llvm::FunctionType::get(ptrTy, {llvm::Type::getInt32Ty(context), ptrTy, ptrTy}, false));
                llvm::Value* opCode = llvm::ConstantInt::get(llvm::Type::getInt32Ty(context), static_cast<int32_t>(node->binaryOp));
                return builder.CreateCall(fn, {opCode, lhs, rhs});
            }

            case ExprKind::Unary: {
                llvm::Value* operand = buildQuoteTree(node->lhs);
                if (!operand) return nullptr;
                llvm::FunctionCallee fn = module.getOrInsertFunction("frust_ast_unary",
                    llvm::FunctionType::get(ptrTy, {llvm::Type::getInt32Ty(context), ptrTy}, false));
                llvm::Value* opCode = llvm::ConstantInt::get(llvm::Type::getInt32Ty(context), static_cast<int32_t>(node->unaryOp));
                return builder.CreateCall(fn, {opCode, operand});
            }

            case ExprKind::Unquote: {
                llvm::Value* liveVal = compileExpr(node->lhs);
                if (!liveVal) return nullptr;
                llvm::Value* asDouble = coerceToType(liveVal, llvm::Type::getDoubleTy(context));
                llvm::FunctionCallee fn = module.getOrInsertFunction("frust_ast_lit_f64",
                    llvm::FunctionType::get(ptrTy, {llvm::Type::getDoubleTy(context)}, false));
                return builder.CreateCall(fn, {asDouble});
            }

            default:
                Diag() << "frust: codegen error: unsupported inside quote { ... } for now\n";
                return nullptr;
        }
    }

    llvm::Value* compileExpr(const Expr* expr) {
        if (!expr) return nullptr;

        if (emitDebugTicks && expr->loc.line > 0 && !blockTerminated) {
            llvm::FunctionCallee dbgTickFn = module.getOrInsertFunction(
                "frust_dbg_tick",
                llvm::FunctionType::get(builder.getVoidTy(), {builder.getInt32Ty(), builder.getInt32Ty()}, false)
            );
            builder.CreateCall(dbgTickFn, {
                llvm::ConstantInt::get(builder.getInt32Ty(), expr->loc.line),
                llvm::ConstantInt::get(builder.getInt32Ty(), expr->loc.col)
            });
        }

        switch (expr->kind) {
            case ExprKind::IntLiteral:
                return llvm::ConstantInt::get(context, llvm::APInt(64, static_cast<uint64_t>(expr->intValue), true));
            case ExprKind::FloatLiteral:
                return llvm::ConstantFP::get(context, llvm::APFloat(expr->floatValue));
            case ExprKind::BoolLiteral:
                return llvm::ConstantInt::get(context, llvm::APInt(1, expr->boolValue ? 1u : 0u));

            // A null-terminated i8* global constant - the `String` type
            // (see resolveType) is exactly this pointer, nothing richer
            // (no length-prefixed/owned string type exists yet).
            case ExprKind::StringLiteral: {
                llvm::Constant* strConst = llvm::ConstantDataArray::getString(context, expr->text);
                auto* global = new llvm::GlobalVariable(module, strConst->getType(), true,
                    llvm::GlobalValue::PrivateLinkage, strConst, ".str");
                return builder.CreatePointerCast(global, llvm::PointerType::getUnqual(context));
            }

            case ExprKind::Identifier: {
                // `null` - a null pointer constant, same `ptr` representation
                // as String/any struct/any function value here. Recognized
                // as a magic identifier rather than a real keyword/grammar
                // token: mem.fr and file_io.fr already document needing this
                // exact thing ("no way to pass a null String literal") for
                // things like a caller-optional buffer or (as of this
                // change) CreateThread/pthread_create's optional out-params.
                // No Frust-level way to *test* a value against null yet
                // (no pointer-equality comparison implemented) - this only
                // covers producing one to pass outward, not consuming one
                // back.
                if (expr->text == "null") {
                    return llvm::ConstantPointerNull::get(llvm::PointerType::getUnqual(context));
                }
                auto it = namedValues.find(expr->text);
                if (it == namedValues.end()) {
                    // Not a local/param - if it names a known top-level
                    // function and we're not the callee of an immediate
                    // Call (compileCall handles that path itself, straight
                    // to a `call` instruction), treat the bare name as a
                    // C-style function-to-pointer decay: the function's own
                    // address, exactly the same `ptr` representation String
                    // already uses (see resolveType's String case) - so it
                    // can be stored into a String-typed local, passed to an
                    // extern fn expecting one, or held in a struct field,
                    // with zero new type-system surface. Frust code can't
                    // yet call this value back indirectly (no ExprKind for
                    // an indirect call) - that's a real, separate feature,
                    // not implemented by this change. This exists to let a
                    // Frust function's address reach a C API that invokes
                    // it itself, e.g. CreateThread/pthread_create's start
                    // routine.
                    if (llvm::Function* fn = module.getFunction(expr->text)) {
                        return fn;
                    }
                    Diag() << "frust: codegen error: unknown identifier '" << expr->text << "'\n";
                    return nullptr;
                }
                // Struct-typed bindings are always pointer-represented (see
                // namedValueStructType's declaration) - return the address
                // as-is, never auto-load. Auto-loading would produce an LLVM
                // aggregate value, breaking every GEP-based field-access/
                // mutation/method-dispatch path that assumes "a struct value
                // in hand is always its address."
                if (auto ownIt = ownedCollections.find(expr->text);
                    ownIt != ownedCollections.end() && movedCollectionSlots.count(ownIt->second.slot)) {
                    Diag() << "frust: codegen error: '" << expr->text << "' was moved and can't be used here\n";
                    hadCodegenError = true;
                    return nullptr;
                }
                if (namedValueStructType.count(expr->text)) return it->second;
                if (auto* alloca = llvm::dyn_cast<llvm::AllocaInst>(it->second)) {
                    return builder.CreateLoad(alloca->getAllocatedType(), alloca, expr->text);
                }
                return it->second;
            }

            case ExprKind::Path: {
                std::string fullName = expr->pathSegments.front();
                for (size_t i = 1; i < expr->pathSegments.size(); ++i) fullName += "::" + expr->pathSegments[i];
                auto it = namedValues.find(fullName);
                if (it != namedValues.end()) return it->second;
                if (!currentNamespace.empty()) {
                    it = namedValues.find(currentNamespace + "::" + fullName);
                    if (it != namedValues.end()) return it->second;
                }

                // A bare no-payload variant reference (`Piece::King`, no
                // call syntax needed since there's nothing to pass) -
                // LANGUAGE_GAPS.md's algebraic-data-types work. Dispatches
                // to the SAME synthesized constructor function every other
                // variant already goes through via ordinary Call syntax
                // (synthesizeEnumVariantConstructor) - invoked directly
                // here with zero arguments, since a bare path (no
                // trailing "(...)") never reaches compileCall's own
                // dispatch at all. Only ever matches a non-generic enum's
                // constructor, or a generic one that happens to already be
                // monomorphized under this exact bare name (neither
                // possible generically without a turbofish, which needs
                // call syntax anyway - consistent with Result::ok/
                // Option::some's existing convention).
                if (expr->pathSegments.size() == 2) {
                    auto variantMapIt = enumVariantIndex.find(expr->pathSegments[0]);
                    if (variantMapIt != enumVariantIndex.end() && variantMapIt->second.count(expr->pathSegments[1])) {
                        if (llvm::Function* ctorFn = module.getFunction(fullName)) {
                            return builder.CreateCall(ctorFn, {});
                        }
                    }
                }

                Diag() << "frust: codegen error: unknown path '" << fullName << "'\n";
                return nullptr;
            }

            case ExprKind::Binary: return compileBinary(*expr);
            case ExprKind::Unary: return compileUnary(*expr);
            case ExprKind::Call: return adoptCallResult(*expr, compileCall(*expr));
            case ExprKind::If: return compileIf(*expr);
            case ExprKind::Match: return compileMatch(*expr);
            case ExprKind::While: return compileWhile(*expr);
            case ExprKind::Loop: return compileLoop(*expr);
            case ExprKind::For: return compileFor(*expr);
            case ExprKind::Break: return compileBreak(*expr);
            case ExprKind::Continue: return compileContinue(*expr);
            case ExprKind::StructLiteral: return compileStructLiteral(*expr);
            case ExprKind::SmartPtrNew:
                if (expr->smartPtrKind == SmartPtrKind::Weak) return compileWeakNew(*expr);
                return compileHeapStructLiteral(*expr);
            case ExprKind::EnumVariantNew: return compileEnumVariantNew(*expr);
            case ExprKind::Closure: return compileClosureLiteral(*expr);
            case ExprKind::ArrayLiteral: return compileArrayLiteral(*expr);
            case ExprKind::Index: return compileIndex(*expr);
            case ExprKind::Member: return compileMember(*expr);
            case ExprKind::Assign: return compileAssign(*expr);

            case ExprKind::Let: {
                // `Vector::new()` construction (LANGUAGE_GAPS.md #3) -
                // recognized HERE, before the generic compileExpr(expr->lhs)
                // below, because `Vector::new()`'s call site has no way to
                // know the element type T on its own (Frust has no real
                // generic function syntax) - only this let's own type
                // annotation ever carries it. compileCall has no access to
                // that context, so this can't be handled there.
                if (expr->typeAnnotation && expr->typeAnnotation->name == "Vector"
                    && expr->typeAnnotation->genericArgs.size() == 1
                    && !expr->typeAnnotation->genericArgs[0].isIntConst
                    && expr->typeAnnotation->genericArgs[0].type
                    && expr->lhs->kind == ExprKind::Call
                    && expr->lhs->lhs->kind == ExprKind::Path
                    && expr->lhs->lhs->pathSegments.size() == 2
                    && expr->lhs->lhs->pathSegments[0] == "Vector"
                    && expr->lhs->lhs->pathSegments[1] == "new") {
                    CollectionType vecType;
                    if (collectionTypeOf(expr->typeAnnotation, vecType) != 1) return nullptr;
                    llvm::Value* header = compileVectorNew();
                    if (!header) return nullptr;
                    bindOwnedCollection(expr->text, header, vecType, expr->isMut);
                    return header;
                }

                // `Array<N>::new()` construction -- same reasoning as
                // Vector::new() above (the call site alone can't carry N;
                // only this let's own type annotation does), mirrored with
                // isIntConst true instead of false since Array's parameter
                // is the fixed size, not an element type.
                if (expr->typeAnnotation && expr->typeAnnotation->name == "Array"
                    && expr->lhs->kind == ExprKind::Call
                    && expr->lhs->lhs->kind == ExprKind::Path
                    && expr->lhs->lhs->pathSegments.size() == 2
                    && expr->lhs->lhs->pathSegments[0] == "Array"
                    && expr->lhs->lhs->pathSegments[1] == "new") {
                    std::string elemTypeName;
                    int64_t count = 0;
                    // Array<N> (sugar for Array<i64, N>), or Array<T, N>
                    // with an explicit element type -- "default int but
                    // allow specify type and size."
                    if (getArrayTypeInfo(expr->typeAnnotation, elemTypeName, count)) {
                        if (count <= 0) {
                            Diag() << "frust: codegen error: Array<" << count << "> - size must be a positive integer\n";
                            return nullptr;
                        }
                        CollectionType arrType;
                        if (collectionTypeOf(expr->typeAnnotation, arrType) != 1) return nullptr;
                        llvm::Type* elemTy = resolveTypeByName(arrType.elemType);
                        llvm::Value* data = compileArrayNew(elemTy, count);
                        if (!data) return nullptr;
                        bindOwnedCollection(expr->text, data, arrType, expr->isMut);
                        return data;
                    }
                }

                // Generic struct construction (LANGUAGE_GAPS.md #4) -
                // `let r: Result<i64, String> = Result { ... };` or
                // `let r: Result<i64, String> = own Result { ... };`.
                // Same reasoning as Vector::new() above: the literal's
                // own syntax (`Result { ... }`) never carries the
                // concrete type arguments - only this let's type
                // annotation does, so this has to be recognized here,
                // before the generic compileExpr(expr->lhs) below.
                if (expr->typeAnnotation && genericStructTemplates.count(expr->typeAnnotation->name)) {
                    const Expr* literalExpr = expr->lhs;
                    bool isHeap = (literalExpr->kind == ExprKind::SmartPtrNew);
                    if (isHeap) literalExpr = literalExpr->lhs;

                    if (literalExpr && literalExpr->kind == ExprKind::StructLiteral
                        && !literalExpr->pathSegments.empty()
                        && literalExpr->pathSegments.front() == expr->typeAnnotation->name) {
                        std::vector<std::string> concreteArgNames;
                        bool allTypeArgs = true;
                        for (auto& arg : expr->typeAnnotation->genericArgs) {
                            if (arg.isIntConst || !arg.type) { allTypeArgs = false; break; }
                            // Substitute a generic-function type parameter
                            // (e.g. `Result<T, E>` written inside
                            // Result::ok<T,E>'s own body) through
                            // currentGenericSubstitution - reads the raw
                            // AST name directly rather than going through
                            // resolveType/resolveStructTypeName, so it
                            // needs its own explicit lookup here.
                            auto subIt = currentGenericSubstitution.find(arg.type->name);
                            concreteArgNames.push_back(subIt != currentGenericSubstitution.end() ? subIt->second : arg.type->name);
                        }
                        if (!allTypeArgs) {
                            Diag() << "frust: codegen error: '" << expr->typeAnnotation->name
                                       << "' type arguments must be types, not integers\n";
                            return nullptr;
                        }
                        if (!getOrCreateMonomorphizedStruct(expr->typeAnnotation->name, concreteArgNames)) return nullptr;
                        std::string mangled = monomorphizedStructName(expr->typeAnnotation->name, concreteArgNames);

                        llvm::Value* instancePtr = isHeap
                            ? compileHeapStructLiteral(*expr->lhs, mangled)
                            : compileStructLiteral(*literalExpr, mangled);
                        if (!instancePtr) return nullptr;
                        ownedCollections.erase(expr->text);
                        borrowedCollections.erase(expr->text);
                        namedValues[expr->text] = instancePtr;
                        namedValueStructType[expr->text] = mangled;
                        return instancePtr;
                    }
                }

                // Array/Vector bindings (FrustLang#47): an owned binding moved in, or a call's result taken, makes
                // this binding an owner; anything else (a parameter, a field, an if/match/block over bindings) makes
                // it a borrow of the bindings it can refer to.
                {
                    CollectionType collType;
                    int annotated = collectionTypeOf(expr->typeAnnotation, collType);
                    if (annotated < 0) return nullptr;
                    bool isCollection = annotated == 1;
                    const Expr* init = expr->lhs;
                    if (!isCollection && !expr->typeAnnotation) isCollection = inferCollectionType(init, collType);
                    if (isCollection) {
                        llvm::Value* collVal = compileExpr(init);
                        if (!collVal) return nullptr;
                        bool owns = false;
                        if (init->kind == ExprKind::Identifier && ownedCollections.count(init->text)) {
                            if (!moveOwnedCollection(init->text)) return nullptr;
                            owns = true;
                        } else if (takeTempCollection(collVal)) {
                            owns = true;
                        }
                        if (owns) {
                            bindOwnedCollection(expr->text, collVal, collType, expr->isMut);
                        } else {
                            std::set<std::string> origins;
                            collectionOrigins(init, origins);
                            bindBorrowedCollection(expr->text, collVal, collType, std::move(origins));
                        }
                        return collVal;
                    }
                    ownedCollections.erase(expr->text);
                    borrowedCollections.erase(expr->text);
                }

                auto* val = compileExpr(expr->lhs);
                if (!val) return nullptr;

                // A closure literal is self-describing (its own params/
                // return type are right there in `|params| -> Ret { }`,
                // unlike Vector::new()'s untyped call site above) - so
                // construction itself needs no Let-anchoring, only the
                // resulting SIGNATURE needs recording here, under the
                // bound name, for compileCall's call-dispatch path
                // (namedValueClosureSignature) to use later instead of
                // compileIndirectCall's generic (and wrong, for a fat
                // pointer) plain-pointer-callee assumption.
                if (expr->lhs->kind == ExprKind::Closure) {
                    ClosureSignature sig;
                    for (auto& p : expr->lhs->params) sig.paramTypes.push_back(resolveType(p.type));
                    sig.returnType = expr->lhs->typeAnnotation ? resolveType(expr->lhs->typeAnnotation) : llvm::Type::getVoidTy(context);
                    namedValueClosureSignature[expr->text] = sig;
                }

                // Record the pointee type for a `raw* T`-typed let,
                // regardless of which storage branch below actually
                // runs (plain/mut/struct) - this is bookkeeping for
                // compileUnary's Deref case (LANGUAGE_GAPS.md #1), not
                // a change to how the value itself gets stored.
                if (expr->typeAnnotation && expr->typeAnnotation->isRawPointer) {
                    namedValueRawPointeeType[expr->text] = expr->typeAnnotation->name;
                }

                if (expr->typeAnnotation) {
                    if (auto annotatedStructName = resolveStructTypeName(expr->typeAnnotation)) {
                        namedValueStructType[expr->text] = *annotatedStructName;
                    }
                }

                if (expr->typeAnnotation && expr->typeAnnotation->name == "Array") {
                    if (!recordArrayBinding(expr->text, expr->typeAnnotation)) return nullptr;
                }

                // `let x: SomeInterface = <concrete struct value>;` - wrap
                // the concrete pointer as a fat pointer for that interface,
                // using the vtable buildVtable already emitted for this
                // exact (interface, concrete type) pair. Checked before the
                // plain-struct path below since an interface-typed let's
                // initializer is still a concrete struct value at this
                // point (a SineAutomation, say) - it's the DECLARED type
                // that says "treat this polymorphically from here on."
                if (expr->typeAnnotation && interfaceDecls.count(expr->typeAnnotation->name)) {
                    auto concreteTypeName = inferStructTypeName(expr->lhs);
                    if (!concreteTypeName) {
                        Diag() << "frust: codegen error: '" << expr->text << ": " << expr->typeAnnotation->name
                                   << "' needs a struct-valued initializer\n";
                        return nullptr;
                    }
                    llvm::Value* fat = wrapAsInterface(val, expr->typeAnnotation->name, *concreteTypeName);
                    if (!fat) return nullptr;
                    namedValues[expr->text] = fat;
                    namedValueInterfaceType[expr->text] = expr->typeAnnotation->name;
                    return fat;
                }

                auto structTypeName = inferStructTypeName(expr->lhs);
                if (structTypeName) {
                    // Structs are always pointer-represented, and a struct
                    // value already IS an address (StructLiteral allocas
                    // itself) - bind that pointer directly, no extra
                    // wrapping alloca, regardless of `mut`. Note this means
                    // struct field mutation isn't actually gated on `mut`
                    // here - same pre-existing gap as everywhere else in
                    // this file (see the header comment: no real semantic-
                    // analysis pass exists yet), not a new one.
                    namedValues[expr->text] = val;
                    namedValueStructType[expr->text] = *structTypeName;

                    // A shared-refcounted local (LANGUAGE_GAPS.md #7) -
                    // register it for automatic scope-exit drop.
                    // inferSharedTypeName mirrors inferStructTypeName's
                    // own shape (Identifier lookup / direct SmartPtrNew
                    // literal), answering "does this value already hold
                    // a strong shared reference" rather than a type
                    // name (namedValueStructType above already has that).
                    if (inferSharedTypeName(expr->lhs)) {
                        // Rebinding an EXISTING shared name (`let b = a;`)
                        // creates a second strong owner - retain it. A
                        // fresh `shared Foo{...}` construction already
                        // starts its own header at strong=1 and must NOT
                        // be retained again here.
                        if (expr->lhs->kind == ExprKind::Identifier) {
                            retainSharedLocal(expr->lhs->text);
                        }
                        namedValueSharedType.insert(expr->text);
                        if (!sharedScopeStack.empty()) sharedScopeStack.back().push_back(expr->text);
                    } else if (expr->lhs->kind == ExprKind::SmartPtrNew && expr->lhs->smartPtrKind == SmartPtrKind::Own
                               && currentBlockStatements) {
                        // `own T { ... }` automatic drop (LANGUAGE_GAPS.md
                        // #7's remaining piece) - ONLY a FRESH own
                        // construction is ever considered here (never a
                        // rebind like `let b = a;` where `a` is own - own
                        // has no refcount to make a second owner safe,
                        // unlike shared's retain, so a rebind is simply
                        // never tracked at all here; ownValueEscapes
                        // already treats the rebind itself as an escaping
                        // use of `a`, so `a` won't be tracked either -
                        // both names permanently un-freed, matching this
                        // project's own "leak, never double-free" bar).
                        // ownValueEscapes scans the REST of this exact
                        // block (from just after this `let`, onward) - see
                        // that function's own header comment for exactly
                        // what it does and doesn't catch.
                        bool escapes = false;
                        for (size_t j = currentBlockStatementIndex + 1; j < currentBlockStatements->size(); ++j) {
                            if (ownValueEscapes(expr->text, (*currentBlockStatements)[j])) { escapes = true; break; }
                        }
                        if (!escapes) {
                            if (!ownScopeStack.empty()) ownScopeStack.back().push_back(expr->text);
                        }
                    }
                } else if (auto enumTypeName = inferEnumTypeName(expr->lhs)) {
                    // Enums are pointer-represented exactly like structs
                    // (enumVariantIndex's own header comment) - same
                    // direct-bind, no extra wrapping alloca regardless of
                    // `mut`, same reasoning as the struct branch above.
                    namedValues[expr->text] = val;
                    namedValueEnumType[expr->text] = *enumTypeName;
                } else if (auto weakTargetType = inferWeakTypeName(expr->lhs)) {
                    // `weak existing_var`, or a call to a function
                    // declared `-> weak T` (LANGUAGE_GAPS.md #7's
                    // remaining piece - see inferWeakTypeName's own
                    // comment on why the latter is included, narrowly).
                    // Bind the SAME payload pointer a shared reference
                    // would hold, but tracked ONLY via namedValueWeakType,
                    // deliberately NOT namedValueStructType
                    // (inferStructTypeName excludes Weak - see that
                    // function's own comment) - so ordinary field access/
                    // method dispatch can never reach the payload
                    // directly; only `.upgrade()` (compileWeakMethodCall)
                    // may, and only after checking strongCount first.
                    namedValues[expr->text] = val;
                    namedValueWeakType[expr->text] = *weakTargetType;
                } else if (expr->isMut) {
                    llvm::Function* theFunction = builder.GetInsertBlock()->getParent();
                    llvm::IRBuilder<> tmpBuilder(&theFunction->getEntryBlock(), theFunction->getEntryBlock().begin());
                    llvm::AllocaInst* alloca = tmpBuilder.CreateAlloca(val->getType(), nullptr, expr->text);
                    builder.CreateStore(val, alloca);
                    namedValues[expr->text] = alloca;
                } else {
                    namedValues[expr->text] = val;
                }
                return val;
            }

            case ExprKind::Return: {
                auto* val = compileExpr(expr->lhs);
                if (!val) return nullptr;
                // A returned Array/Vector leaves the function owned by the caller (moved or taken here); then every
                // open block's owned collections and every pending temporary are freed (FrustLang#47).
                {
                    CollectionType retColl;
                    int returnsCollection = collectionTypeOf(currentFnReturnTypeExpr, retColl);
                    if (returnsCollection < 0) return nullptr;
                    if (returnsCollection == 1 && !takeOwnershipOf(expr->lhs, val, "returning an Array or Vector", true)) return nullptr;
                    dropTempScopesFrom(0);
                    dropCollectionScopesFrom(0);
                }
                // Was CreateRet(val) unconditionally - only the implicit
                // block-tail-value return path (end of compileFunction)
                // coerced to the function's declared return type. An
                // explicit `return expr` bypassed coercion entirely,
                // producing an LLVM verifier failure ("ret float ...
                // double") for anything needing float<->double or
                // int<->float promotion - e.g. spec's own
                // f32-refinement-typed parameter returned from an f64
                // function.
                llvm::Value* coerced = currentFnRetType ? coerceToType(val, currentFnRetType) : val;

                // `return` exits every enclosing scope at once (unlike
                // break/continue, which only exit up to the nearest
                // loop) - drop every open frame, skipping the returned
                // name itself if it's a bare identifier (ownership is
                // leaving the function, not ending here).
                std::string skipName = (expr->lhs->kind == ExprKind::Identifier) ? expr->lhs->text : std::string();
                for (auto scopeIt = sharedScopeStack.rbegin(); scopeIt != sharedScopeStack.rend(); ++scopeIt) {
                    emitScopeDrops(*scopeIt, skipName);
                }
                // Same skipName gates ownScopeStack's own drops too
                // (LANGUAGE_GAPS.md #7) - `return name;` propagates
                // ownership out of the function, not ending it here.
                for (auto scopeIt = ownScopeStack.rbegin(); scopeIt != ownScopeStack.rend(); ++scopeIt) {
                    emitOwnScopeDrops(*scopeIt, skipName);
                }

                builder.CreateRet(coerced);
                blockTerminated = true;
                return val;
            }

            case ExprKind::Block: {
                sharedScopeStack.push_back({});
                ownScopeStack.push_back({});
                collectionScopeStack.push_back({});
                // Real block-level lexical scoping (LANGUAGE_GAPS.md #10):
                // snapshot every namedValue* side table on entry and restore
                // on every exit path, so a `let` inside this block can't
                // leak into (or clobber) the enclosing scope once the block
                // ends. Mirrors the closure-literal trampoline's own
                // whole-map save/restore (compileClosureLiteral, below) -
                // same pattern, scoped to this block instead of a whole new
                // function. sharedScopeStack itself is intentionally NOT
                // included here - it already has its own correct per-block
                // push/pop lifecycle for drop tracking, above and below.
                auto savedNamedValues = namedValues;
                auto savedStructType = namedValueStructType;
                auto savedRawPointee = namedValueRawPointeeType;
                auto savedVectorElem = namedValueVectorElementType;
                auto savedArraySize = namedValueArraySize;
                auto savedArrayElem = namedValueArrayElementType;
                auto savedInterfaceType = namedValueInterfaceType;
                auto savedClosureSig = namedValueClosureSignature;
                auto savedSharedType = namedValueSharedType;
                auto savedEnumType = namedValueEnumType;
                auto savedWeakType = namedValueWeakType;
                auto savedOwnedCollections = ownedCollections;
                auto savedBorrowedCollections = borrowedCollections;
                auto restoreNamedValueState = [&]() {
                    namedValues = savedNamedValues;
                    namedValueStructType = savedStructType;
                    namedValueRawPointeeType = savedRawPointee;
                    namedValueVectorElementType = savedVectorElem;
                    namedValueArraySize = savedArraySize;
                    namedValueArrayElementType = savedArrayElem;
                    namedValueInterfaceType = savedInterfaceType;
                    namedValueClosureSignature = savedClosureSig;
                    namedValueSharedType = savedSharedType;
                    namedValueEnumType = savedEnumType;
                    namedValueWeakType = savedWeakType;
                    ownedCollections = savedOwnedCollections;
                    borrowedCollections = savedBorrowedCollections;
                };

                auto savedBlockStatements = currentBlockStatements;
                auto savedBlockStatementIndex = currentBlockStatementIndex;
                currentBlockStatements = &expr->statements;

                // Each statement gets its own frame of temporaries (FrustLang#47): a call's Array/Vector result
                // nobody took is freed when its statement ends. The tail statement's own value, if it is such a
                // temporary, moves up to the enclosing statement as this block's value.
                llvm::Value* last = nullptr;
                for (size_t i = 0; i < expr->statements.size(); ++i) {
                    if (blockTerminated) break;
                    currentBlockStatementIndex = i;
                    tempScopeStack.push_back({});
                    last = compileExpr(expr->statements[i]);
                    if (!last) {
                        tempScopeStack.pop_back();
                        sharedScopeStack.pop_back();
                        ownScopeStack.pop_back();
                        collectionScopeStack.pop_back();
                        currentBlockStatements = savedBlockStatements;
                        currentBlockStatementIndex = savedBlockStatementIndex;
                        restoreNamedValueState();
                        return nullptr;
                    }
                    std::vector<TempCollection> statementTemps = std::move(tempScopeStack.back());
                    tempScopeStack.pop_back();
                    if (blockTerminated) break;   // return/break/continue already freed this frame
                    bool isTail = (i + 1 == expr->statements.size());
                    auto mapped = isTail ? tempSlotsOfValue.find(last) : tempSlotsOfValue.end();
                    for (auto tempIt = statementTemps.rbegin(); tempIt != statementTemps.rend(); ++tempIt) {
                        bool propagates = mapped != tempSlotsOfValue.end()
                            && std::find(mapped->second.begin(), mapped->second.end(), tempIt->slot) != mapped->second.end();
                        if (propagates) {
                            if (tempScopeStack.empty()) tempScopeStack.push_back({});
                            tempScopeStack.back().push_back(*tempIt);
                        } else {
                            dropCollectionSlot(tempIt->slot, tempIt->type);
                        }
                    }
                }
                currentBlockStatements = savedBlockStatements;
                currentBlockStatementIndex = savedBlockStatementIndex;
                if (!blockTerminated) {
                    // A bare-identifier tail statement is this block's own
                    // value propagating OUT (to an enclosing block/let/
                    // return) - if it names one of THIS scope's own
                    // shared-owning locals, skip dropping it here (see
                    // namedValueSharedType's header comment: ownership
                    // genuinely leaves untouched, tracked no further). The
                    // llvm::Value* itself is already captured in `last`
                    // above, so restoring the NAME bindings below doesn't
                    // lose it - only the binding, not the value, disappears.
                    // Same skipName also gates ownScopeStack's own drops
                    // (LANGUAGE_GAPS.md #7) - an own-bound name propagating
                    // out as this block's own tail must not be freed here.
                    std::string skipName;
                    if (!expr->statements.empty() && expr->statements.back()->kind == ExprKind::Identifier) {
                        skipName = expr->statements.back()->text;
                    }
                    // An Array/Vector owned by this block and named as its tail moves out as a temporary of the
                    // enclosing statement; a tail that borrows from one of this block's own collections would
                    // outlive it (FrustLang#47).
                    const Expr* tail = expr->statements.empty() ? nullptr : expr->statements.back();
                    auto ownedHere = [&](const std::string& name) -> const OwnedCollection* {
                        auto ownIt = ownedCollections.find(name);
                        if (ownIt == ownedCollections.end()) return nullptr;
                        for (auto& o : collectionScopeStack.back()) if (o.slot == ownIt->second.slot) return &o;
                        return nullptr;
                    };
                    if (tail && tail->kind == ExprKind::Identifier && ownedHere(tail->text)) {
                        const OwnedCollection* owned = ownedHere(tail->text);
                        llvm::AllocaInst* tempSlot = makeCollectionSlot("tmp.own");
                        builder.CreateStore(last, tempSlot);
                        builder.CreateStore(llvm::ConstantPointerNull::get(llvm::PointerType::getUnqual(context)), owned->slot);
                        if (tempScopeStack.empty()) tempScopeStack.push_back({});
                        tempScopeStack.back().push_back({tempSlot, owned->type});
                        tempSlotsOfValue[last] = {tempSlot};
                    } else if (tail && !isTempCollection(last)) {
                        std::set<std::string> origins;
                        collectionOrigins(tail, origins);
                        for (auto& origin : origins) {
                            if (ownedHere(origin)) {
                                Diag() << "frust: codegen error: this block's value borrows '" << origin
                                       << "', which is freed when the block ends\n";
                                hadCodegenError = true;
                                sharedScopeStack.pop_back();
                                ownScopeStack.pop_back();
                                collectionScopeStack.pop_back();
                                restoreNamedValueState();
                                return nullptr;
                            }
                        }
                    }
                    emitScopeDrops(sharedScopeStack.back(), skipName);
                    emitOwnScopeDrops(ownScopeStack.back(), skipName);
                    dropCollectionFrame(collectionScopeStack.back());
                }
                sharedScopeStack.pop_back();
                ownScopeStack.pop_back();
                collectionScopeStack.pop_back();
                restoreNamedValueState();
                return last;
            }

            case ExprKind::Perform: return compilePerform(*expr);
            case ExprKind::Handle: return compileHandle(*expr);
            case ExprKind::Resume: return compileResume(*expr);

            case ExprKind::Quote: return buildQuoteTree(expr->lhs);

            // A pure marker in this design - build_time { ... } is just an
            // ordinary block that happens to (usually) end in a quote.
            // Everything before that (the `let a = coefficients[0]` style
            // setup) is completely normal live code, run every time this
            // function is actually called.
            case ExprKind::BuildTime: return compileExpr(expr->lhs);

            // Reached only when `unquote(...)` shows up somewhere
            // buildQuoteTree's own walk didn't already handle it - i.e.
            // used outside a quote { ... } block, which is meaningless
            // (there's no template being spliced into).
            case ExprKind::Unquote:
                Diag() << "frust: codegen error: unquote() is only valid inside quote { ... }\n";
                hadCodegenError = true;
                return nullptr;

            case ExprKind::Cast: {
                llvm::Value* val = compileExpr(expr->lhs);
                if (!val) return nullptr;
                llvm::Type* targetTy = resolveType(expr->typeAnnotation);
                if (!targetTy) {
                    Diag() << "frust: codegen error: invalid cast type\n";
                    hadCodegenError = true;
                    return nullptr;
                }
                if (val->getType()->isPointerTy() && targetTy->isPointerTy()) {
                    return val;
                }
                return coerceToType(val, targetTy);
            }

            default:
                Diag() << "frust: codegen does not support this expression kind yet\n";
                hadCodegenError = true;
                return nullptr;
        }
    }

    // Vec<N> operands - handled here, before compileBinary's scalar isFloat
    // check, since isFloatingPointTy() returns false for <N x float> (it
    // only recognizes scalar FP kinds); left unguarded, two Vec<N> operands
    // would fall into compileBinary's integer branch and crash calling
    // getIntegerBitWidth() on a vector type.
    llvm::Value* compileVectorBinary(const Expr& expr, llvm::Value* lhs, llvm::Value* rhs) {
        bool lhsVec = lhs->getType()->isVectorTy();
        bool rhsVec = rhs->getType()->isVectorTy();

        if (expr.binaryOp == BinaryOp::Add || expr.binaryOp == BinaryOp::Sub) {
            if (!lhsVec || !rhsVec) {
                Diag() << "frust: codegen error: '+'/'-' needs two Vec<N> operands of the same size (vector-scalar +/- isn't supported)\n";
                return nullptr;
            }
            unsigned lw = llvm::cast<llvm::FixedVectorType>(lhs->getType())->getNumElements();
            unsigned rw = llvm::cast<llvm::FixedVectorType>(rhs->getType())->getNumElements();
            if (lw != rw) {
                Diag() << "frust: codegen error: Vec<" << lw << "> and Vec<" << rw << "> have different sizes\n";
                return nullptr;
            }
            return expr.binaryOp == BinaryOp::Add
                ? builder.CreateFAdd(lhs, rhs, "vaddtmp")
                : builder.CreateFSub(lhs, rhs, "vsubtmp");
        }

        if (expr.binaryOp == BinaryOp::Mul || expr.binaryOp == BinaryOp::Div) {
            if (lhsVec && rhsVec) {
                Diag() << "frust: codegen error: '*'/'/ ' between two vectors is ambiguous - use dot(a, b) for a dot product\n";
                return nullptr;
            }
            if (expr.binaryOp == BinaryOp::Div && !lhsVec) {
                Diag() << "frust: codegen error: scalar / Vec<N> is not supported - only Vec<N> / scalar\n";
                return nullptr;
            }
            llvm::Value* vec = lhsVec ? lhs : rhs;
            llvm::Value* scalar = lhsVec ? rhs : lhs;
            scalar = coerceToType(scalar, llvm::Type::getFloatTy(context));
            unsigned count = llvm::cast<llvm::FixedVectorType>(vec->getType())->getNumElements();
            llvm::Value* splat = builder.CreateVectorSplat(count, scalar);
            return expr.binaryOp == BinaryOp::Mul
                ? builder.CreateFMul(vec, splat, "vmultmp")
                : builder.CreateFDiv(vec, splat, "vdivtmp");
        }

        Diag() << "frust: codegen does not support this operator on Vec<N> yet\n";
        return nullptr;
    }

    llvm::Value* compileBinary(const Expr& expr) {
        auto* lhs = compileExpr(expr.lhs);
        auto* rhs = compileExpr(expr.rhs);
        if (!lhs || !rhs) return nullptr;

        // Pointer + integer arithmetic (`raw* T`) - LANGUAGE_GAPS.md #1.
        // Checked before anything else below: a raw pointer's LLVM type
        // is an opaque `ptr`, indistinguishable from String/a struct
        // pointer/any other pointer-shaped value in this file, so only
        // the STATIC AST-level type (inferRawPointeeTypeName) can say
        // "this operand is actually a raw pointer, do GEP-based element-
        // stride arithmetic, not integer add/sub." `ptr - n` is
        // supported (negate the offset, same GEP); `n - ptr` and
        // `ptr - ptr` (pointer difference) are not - a real, separate
        // feature (needs sizeof-based division), not attempted here.
        if (expr.binaryOp == BinaryOp::Add || expr.binaryOp == BinaryOp::Sub) {
            auto lhsPointee = inferRawPointeeTypeName(expr.lhs);
            if (lhsPointee) {
                llvm::Type* elemTy = resolveTypeByName(*lhsPointee);
                llvm::Value* offset = (expr.binaryOp == BinaryOp::Sub)
                    ? builder.CreateNeg(rhs, "negoffset") : rhs;
                return builder.CreateGEP(elemTy, lhs, offset, "ptraddtmp");
            }
            if (expr.binaryOp == BinaryOp::Add) {
                auto rhsPointee = inferRawPointeeTypeName(expr.rhs);
                if (rhsPointee) {
                    llvm::Type* elemTy = resolveTypeByName(*rhsPointee);
                    return builder.CreateGEP(elemTy, rhs, lhs, "ptraddtmp");
                }
            }
        }

        if (lhs->getType()->isVectorTy() || rhs->getType()->isVectorTy()) {
            return compileVectorBinary(expr, lhs, rhs);
        }

        bool isFloat = lhs->getType()->isFloatingPointTy() || rhs->getType()->isFloatingPointTy();

        if (isFloat) {
            if (!lhs->getType()->isFloatingPointTy()) lhs = builder.CreateSIToFP(lhs, rhs->getType());
            if (!rhs->getType()->isFloatingPointTy()) rhs = builder.CreateSIToFP(rhs, lhs->getType());
            if (lhs->getType() != rhs->getType()) rhs = builder.CreateFPCast(rhs, lhs->getType());
        } else if (lhs->getType() != rhs->getType()) {
            // A `bool` (i1) widened via SIGN extension is a real bug, not
            // just a style choice: SExt treats a 1-bit value's only bit as
            // the sign bit, so `true` (bit pattern 1) becomes -1 (all bits
            // set) instead of 1. Every other integer width in this
            // language is genuinely signed, so SExt is correct there -
            // bool is the one exception, and needs zero extension instead
            // (true -> 1, false -> 0, regardless of target width).
            unsigned lw = lhs->getType()->getIntegerBitWidth();
            unsigned rw = rhs->getType()->getIntegerBitWidth();
            if (lw < rw) {
                lhs = lhs->getType()->isIntegerTy(1) ? builder.CreateZExt(lhs, rhs->getType()) : builder.CreateSExt(lhs, rhs->getType());
            } else {
                rhs = rhs->getType()->isIntegerTy(1) ? builder.CreateZExt(rhs, lhs->getType()) : builder.CreateSExt(rhs, lhs->getType());
            }
        }

        switch (expr.binaryOp) {
            case BinaryOp::Add: return isFloat ? builder.CreateFAdd(lhs, rhs, "addtmp") : builder.CreateAdd(lhs, rhs, "addtmp");
            case BinaryOp::Sub: return isFloat ? builder.CreateFSub(lhs, rhs, "subtmp") : builder.CreateSub(lhs, rhs, "subtmp");
            case BinaryOp::Mul: return isFloat ? builder.CreateFMul(lhs, rhs, "multmp") : builder.CreateMul(lhs, rhs, "multmp");
            case BinaryOp::Div: return isFloat ? builder.CreateFDiv(lhs, rhs, "divtmp") : builder.CreateSDiv(lhs, rhs, "divtmp");
            case BinaryOp::Mod: return isFloat ? builder.CreateFRem(lhs, rhs, "modtmp") : builder.CreateSRem(lhs, rhs, "modtmp");
            case BinaryOp::Eq:  return isFloat ? builder.CreateFCmpOEQ(lhs, rhs, "eqtmp") : builder.CreateICmpEQ(lhs, rhs, "eqtmp");
            case BinaryOp::Neq: return isFloat ? builder.CreateFCmpONE(lhs, rhs, "netmp") : builder.CreateICmpNE(lhs, rhs, "netmp");
            case BinaryOp::Lt:  return isFloat ? builder.CreateFCmpOLT(lhs, rhs, "lttmp") : builder.CreateICmpSLT(lhs, rhs, "lttmp");
            case BinaryOp::Gt:  return isFloat ? builder.CreateFCmpOGT(lhs, rhs, "gttmp") : builder.CreateICmpSGT(lhs, rhs, "gttmp");
            case BinaryOp::Le:  return isFloat ? builder.CreateFCmpOLE(lhs, rhs, "letmp") : builder.CreateICmpSLE(lhs, rhs, "letmp");
            case BinaryOp::Ge:  return isFloat ? builder.CreateFCmpOGE(lhs, rhs, "getmp") : builder.CreateICmpSGE(lhs, rhs, "getmp");
            // Bitwise ops are integer-only - no meaningful bit pattern to
            // AND/OR/XOR/shift for a float, so these error rather than
            // silently reinterpreting bits (same "explicit, not implicit"
            // stance as the rest of this codegen). Shr uses an arithmetic
            // (sign-preserving) shift, matching how C/Rust's `>>` behaves
            // on a signed integer by default - Frust's integers are signed
            // throughout (see compileBinary's existing SExt/ICmpS* usage).
            case BinaryOp::BitOr:
                if (isFloat) { Diag() << "frust: codegen error: '|' is not defined for float operands\n"; return nullptr; }
                return builder.CreateOr(lhs, rhs, "ortmp");
            case BinaryOp::BitXor:
                if (isFloat) { Diag() << "frust: codegen error: '^' is not defined for float operands\n"; return nullptr; }
                return builder.CreateXor(lhs, rhs, "xortmp");
            case BinaryOp::BitAnd:
                if (isFloat) { Diag() << "frust: codegen error: '&' is not defined for float operands\n"; return nullptr; }
                return builder.CreateAnd(lhs, rhs, "andtmp");
            case BinaryOp::Shl:
                if (isFloat) { Diag() << "frust: codegen error: '<<' is not defined for float operands\n"; return nullptr; }
                return builder.CreateShl(lhs, rhs, "shltmp");
            case BinaryOp::Shr:
                if (isFloat) { Diag() << "frust: codegen error: '>>' is not defined for float operands\n"; return nullptr; }
                return builder.CreateAShr(lhs, rhs, "shrtmp");
        }
        return nullptr;
    }

    // Deref (`*expr`, for `raw* T`) - LANGUAGE_GAPS.md #1. Reads the
    // pointee type from namedValueRawPointeeType (inferRawPointeeTypeName)
    // rather than from `operand`'s own LLVM type, which - like every
    // other pointer-shaped value in this file - is opaque and carries no
    // pointee info.
    llvm::Value* compileUnary(const Expr& expr) {
        auto* operand = compileExpr(expr.lhs);
        if (!operand) return nullptr;

        switch (expr.unaryOp) {
            case UnaryOp::Neg:
                return operand->getType()->isFloatingPointTy()
                    ? builder.CreateFNeg(operand, "negtmp")
                    : builder.CreateNeg(operand, "negtmp");
            case UnaryOp::Not:
                return builder.CreateNot(operand, "nottmp");
            case UnaryOp::Deref: {
                auto pointeeTypeName = inferRawPointeeTypeName(expr.lhs);
                if (!pointeeTypeName) {
                    Diag() << "frust: codegen error: cannot dereference - only a raw*-typed "
                                 "named variable or parameter can be dereferenced today\n";
                    return nullptr;
                }
                llvm::Type* pointeeTy = resolveTypeByName(*pointeeTypeName);
                return builder.CreateLoad(pointeeTy, operand, "derefload");
            }
        }
        return nullptr;
    }

    llvm::Value* compileAssign(const Expr& expr) {
        // Assigning an Array/Vector (FrustLang#47): the target must own it; the new value must be ownable (new, a
        // call's result, or an owned binding moved in); the old value is freed once the new one is in hand.
        if (expr.lhs->kind == ExprKind::Identifier) {
            const std::string& name = expr.lhs->text;
            if (borrowedCollections.count(name)) {
                Diag() << "frust: codegen error: cannot assign to '" << name << "' - it borrows an Array or Vector it doesn't own\n";
                hadCodegenError = true;
                return nullptr;
            }
            auto ownIt = ownedCollections.find(name);
            if (ownIt != ownedCollections.end()) {
                OwnedCollection owned = ownIt->second;
                if (!owned.isMut) {
                    Diag() << "frust: codegen error: cannot assign to immutable '" << name << "' (declare it `let mut`)\n";
                    hadCodegenError = true;
                    return nullptr;
                }
                if (expr.rhs->kind == ExprKind::Identifier && expr.rhs->text == name) return compileExpr(expr.rhs);  // x = x
                if (hasLiveBorrowOf(name)) {
                    Diag() << "frust: codegen error: cannot assign to '" << name << "' while a borrow of it is in scope\n";
                    hadCodegenError = true;
                    return nullptr;
                }
                llvm::Value* newVal = compileOwnedCollectionValue(expr.rhs, owned.type, "assigning to an Array or Vector");
                if (!newVal) return nullptr;
                dropCollectionSlot(owned.slot, owned.type);
                builder.CreateStore(newVal, owned.slot);
                movedCollectionSlots.erase(owned.slot);
                return newVal;
            }
        }
        if (expr.lhs->kind == ExprKind::Member) {
            CollectionType fieldColl;
            int fieldIsCollection = collectionTypeOf(inferMemberFieldType(*expr.lhs), fieldColl);
            if (fieldIsCollection < 0) return nullptr;
            if (fieldIsCollection == 1) {
                const Expr& member = *expr.lhs;
                auto typeName = inferStructTypeName(member.lhs);
                auto& fieldIndex = structFieldIndex[*typeName];
                llvm::StructType* structTy = structTypes[*typeName];
                llvm::Value* basePtr = compileExpr(member.lhs);
                if (!basePtr) return nullptr;
                llvm::Value* newVal = compileOwnedCollectionValue(expr.rhs, fieldColl, "assigning to an Array or Vector field");
                if (!newVal) return nullptr;
                llvm::Value* fieldPtr = builder.CreateStructGEP(structTy, basePtr, fieldIndex[member.text]);
                emitCollectionFree(builder.CreateLoad(llvm::PointerType::getUnqual(context), fieldPtr, member.text + ".old"), fieldColl);
                builder.CreateStore(newVal, fieldPtr);
                return newVal;
            }
        }
        if (expr.lhs->kind == ExprKind::Member) {
            const Expr& member = *expr.lhs;
            auto typeName = inferStructTypeName(member.lhs);
            if (!typeName) {
                Diag() << "frust: codegen error: cannot assign to a member of an unknown struct type\n";
                return nullptr;
            }
            auto structIt = structTypes.find(*typeName);
            if (structIt == structTypes.end()) {
                Diag() << "frust: codegen error: unknown struct type '" << *typeName << "'\n";
                return nullptr;
            }
            auto& fieldIndex = structFieldIndex[*typeName];
            auto fieldIt = fieldIndex.find(member.text);
            if (fieldIt == fieldIndex.end()) {
                Diag() << "frust: codegen error: struct '" << *typeName << "' has no field '" << member.text << "'\n";
                return nullptr;
            }

            auto* basePtr = compileExpr(member.lhs);
            if (!basePtr) return nullptr;
            auto* val = compileExpr(expr.rhs);
            if (!val) return nullptr;

            llvm::StructType* structTy = structIt->second;
            val = coerceToType(val, structTy->getElementType(fieldIt->second));
            llvm::Value* fieldPtr = builder.CreateStructGEP(structTy, basePtr, fieldIt->second);
            builder.CreateStore(val, fieldPtr);
            return val;
        }

        if (expr.lhs->kind == ExprKind::Index) {
            // `v[i] = x` for a Vector<T> (LANGUAGE_GAPS.md #3's own
            // named, deliberately-deferred follow-on - .push()/.get()/
            // bracket READ covered construction/readback, bracket WRITE
            // didn't). Checked before the Vec<N> SSA-vector case below -
            // a real heap pointer (vectorHeaderType), not an SSA vector
            // value, same "anchor via a named binding" convention this
            // file uses throughout for Vector<T> (compileIndex's own
            // read-path check, mirrored here).
            const Expr& indexExpr = *expr.lhs;
            if (indexExpr.lhs->kind == ExprKind::Member) {
                std::string elemTypeName;
                int64_t count = 0;
                if (getArrayTypeInfo(inferMemberFieldType(*indexExpr.lhs), elemTypeName, count)) {
                    llvm::Value* dataPtr = compileExpr(indexExpr.lhs);
                    if (!dataPtr) return nullptr;
                    llvm::Value* idx = compileExpr(indexExpr.rhs);
                    if (!idx) return nullptr;
                    auto* val = compileExpr(expr.rhs);
                    if (!val) return nullptr;
                    return compileArrayElementStore(dataPtr, idx, val, resolveTypeByName(elemTypeName), count);
                }
            }

            if (expr.lhs->lhs->kind == ExprKind::Identifier) {
                auto vecElemIt = namedValueVectorElementType.find(indexExpr.lhs->text);
                if (vecElemIt != namedValueVectorElementType.end()) {
                    llvm::Value* headerPtr = compileExpr(indexExpr.lhs);
                    if (!headerPtr) return nullptr;
                    llvm::Value* idx = compileExpr(indexExpr.rhs);
                    if (!idx) return nullptr;
                    auto* val = compileExpr(expr.rhs);
                    if (!val) return nullptr;

                    llvm::StructType* hdrTy = vectorHeaderType();
                    llvm::Type* elemTy = resolveTypeByName(vecElemIt->second);
                    llvm::Type* ptrTy = llvm::PointerType::getUnqual(context);
                    llvm::Type* i64Ty = llvm::Type::getInt64Ty(context);

                    // Bounds check - a clear runtime error, not silent
                    // corruption (out-of-bounds writes are the actual
                    // dangerous case a growable collection needs this
                    // for), matching this project's existing bar. Mirrors
                    // emitRefinementCheck's own panic sequence exactly.
                    llvm::Value* lenFieldPtr = builder.CreateStructGEP(hdrTy, headerPtr, 1);
                    llvm::Value* len = builder.CreateLoad(i64Ty, lenFieldPtr, "veclen");
                    llvm::Value* idxOk = builder.CreateAnd(
                        builder.CreateICmpSGE(idx, llvm::ConstantInt::get(i64Ty, 0)),
                        builder.CreateICmpSLT(idx, len));

                    llvm::Function* theFunction = builder.GetInsertBlock()->getParent();
                    llvm::BasicBlock* okBB = llvm::BasicBlock::Create(context, "vecwrite_ok", theFunction);
                    llvm::BasicBlock* panicBB = llvm::BasicBlock::Create(context, "vecwrite_oob", theFunction);
                    builder.CreateCondBr(idxOk, okBB, panicBB);

                    builder.SetInsertPoint(panicBB);
                    llvm::FunctionCallee printFn = module.getOrInsertFunction("frust_print_str",
                        llvm::FunctionType::get(llvm::Type::getVoidTy(context), {ptrTy}, false));
                    llvm::Constant* msgConst = llvm::ConstantDataArray::getString(context, "frust: Vector index out of bounds\n");
                    auto* msgGlobal = new llvm::GlobalVariable(module, msgConst->getType(), true, llvm::GlobalValue::PrivateLinkage, msgConst, ".vec_oob_msg");
                    builder.CreateCall(printFn, {msgGlobal});
                    llvm::FunctionCallee exitFn = module.getOrInsertFunction("exit", llvm::FunctionType::get(llvm::Type::getVoidTy(context), {llvm::Type::getInt32Ty(context)}, false));
                    builder.CreateCall(exitFn, {llvm::ConstantInt::get(llvm::Type::getInt32Ty(context), 1)});
                    builder.CreateUnreachable();

                    builder.SetInsertPoint(okBB);
                    val = coerceToType(val, elemTy);
                    llvm::Value* dataFieldPtr = builder.CreateStructGEP(hdrTy, headerPtr, 0);
                    llvm::Value* dataPtr = builder.CreateLoad(ptrTy, dataFieldPtr, "vecdata");
                    llvm::Value* elemPtr = builder.CreateGEP(elemTy, dataPtr, idx, "vecelemptr");
                    builder.CreateStore(val, elemPtr);
                    return val;
                }
            }

            // `a[i] = x` for an Array<N> -- same bounds-check treatment as
            // Array<N>'s bracket READ (compileIndex), compared against the
            // compile-time constant size instead of a runtime length load.
            if (expr.lhs->lhs->kind == ExprKind::Identifier) {
                auto arrSizeIt = namedValueArraySize.find(indexExpr.lhs->text);
                if (arrSizeIt != namedValueArraySize.end()) {
                    llvm::Value* dataPtr = compileExpr(indexExpr.lhs);
                    if (!dataPtr) return nullptr;
                    llvm::Value* idx = compileExpr(indexExpr.rhs);
                    if (!idx) return nullptr;
                    auto* val = compileExpr(expr.rhs);
                    if (!val) return nullptr;

                    auto elemTypeIt = namedValueArrayElementType.find(indexExpr.lhs->text);
                    llvm::Type* elemTy = elemTypeIt != namedValueArrayElementType.end()
                                              ? resolveTypeByName(elemTypeIt->second)
                                              : llvm::Type::getInt64Ty(context);

                    llvm::Type* i64Ty = llvm::Type::getInt64Ty(context);
                    llvm::Type* ptrTy = llvm::PointerType::getUnqual(context);
                    llvm::Value* idxOk = builder.CreateAnd(
                        builder.CreateICmpSGE(idx, llvm::ConstantInt::get(i64Ty, 0)),
                        builder.CreateICmpSLT(idx, llvm::ConstantInt::get(i64Ty, arrSizeIt->second)));

                    llvm::Function* theFunction = builder.GetInsertBlock()->getParent();
                    llvm::BasicBlock* okBB = llvm::BasicBlock::Create(context, "arraywrite_ok", theFunction);
                    llvm::BasicBlock* panicBB = llvm::BasicBlock::Create(context, "arraywrite_oob", theFunction);
                    builder.CreateCondBr(idxOk, okBB, panicBB);

                    builder.SetInsertPoint(panicBB);
                    llvm::FunctionCallee printFn = module.getOrInsertFunction("frust_print_str",
                        llvm::FunctionType::get(llvm::Type::getVoidTy(context), {ptrTy}, false));
                    llvm::Constant* msgConst = llvm::ConstantDataArray::getString(context, "frust: Array index out of bounds\n");
                    auto* msgGlobal = new llvm::GlobalVariable(module, msgConst->getType(), true, llvm::GlobalValue::PrivateLinkage, msgConst, ".array_oob_msg_write");
                    builder.CreateCall(printFn, {msgGlobal});
                    llvm::FunctionCallee exitFn = module.getOrInsertFunction("exit", llvm::FunctionType::get(llvm::Type::getVoidTy(context), {llvm::Type::getInt32Ty(context)}, false));
                    builder.CreateCall(exitFn, {llvm::ConstantInt::get(llvm::Type::getInt32Ty(context), 1)});
                    builder.CreateUnreachable();

                    builder.SetInsertPoint(okBB);
                    val = coerceToType(val, elemTy);
                    llvm::Value* elemPtr = builder.CreateGEP(elemTy, dataPtr, idx, "arrayelemptr");
                    builder.CreateStore(val, elemPtr);
                    return val;
                }
            }

            // `v[i] = x` for a `mut` Vec<N> variable. Vec<N> values are
            // genuine SSA vector values (see compileArrayLiteral), not
            // pointer-backed - there's no address to GEP into and store
            // through the way struct-field assignment does above.
            // Instead: load the current vector out of v's alloca,
            // CreateInsertElement to produce a NEW vector with index i
            // replaced, store that back - the standard LLVM pattern for
            // "mutating" one lane of an SSA vector value.
            if (indexExpr.lhs->kind != ExprKind::Identifier) {
                Diag() << "frust: codegen error: indexed assignment only supports a plain variable base (v[i] = x, not expr[i] = x)\n";
                return nullptr;
            }
            auto vecIt = namedValues.find(indexExpr.lhs->text);
            if (vecIt == namedValues.end() || !llvm::isa<llvm::AllocaInst>(vecIt->second)) {
                Diag() << "frust: codegen error: cannot assign into an element of immutable or unknown variable '" << indexExpr.lhs->text << "'\n";
                return nullptr;
            }
            auto* vecAlloca = llvm::cast<llvm::AllocaInst>(vecIt->second);
            if (!vecAlloca->getAllocatedType()->isVectorTy()) {
                Diag() << "frust: codegen error: indexed assignment is only supported for Vec<N> variables\n";
                return nullptr;
            }

            auto* idxVal = compileExpr(indexExpr.rhs);
            if (!idxVal) return nullptr;
            auto* val = compileExpr(expr.rhs);
            if (!val) return nullptr;

            llvm::Value* current = builder.CreateLoad(vecAlloca->getAllocatedType(), vecAlloca);
            llvm::Type* elemTy = llvm::cast<llvm::VectorType>(vecAlloca->getAllocatedType())->getElementType();
            val = coerceToType(val, elemTy);
            llvm::Value* updated = builder.CreateInsertElement(current, val, idxVal);
            builder.CreateStore(updated, vecAlloca);
            return val;
        }

        if (expr.lhs->kind == ExprKind::Unary && expr.lhs->unaryOp == UnaryOp::Deref) {
            // `*ptr = value` - LANGUAGE_GAPS.md #1's write side. Same
            // pointee-type lookup as compileUnary's read side
            // (inferRawPointeeTypeName), needed here too so the stored
            // value gets coerced to the right width/kind before the
            // store (e.g. an i32 literal into an `raw* i64` target).
            const Expr& derefTarget = *expr.lhs->lhs;
            auto pointeeTypeName = inferRawPointeeTypeName(&derefTarget);
            if (!pointeeTypeName) {
                Diag() << "frust: codegen error: cannot assign through a dereference - only a "
                             "raw*-typed named variable or parameter can be dereferenced today\n";
                return nullptr;
            }
            auto* ptrVal = compileExpr(&derefTarget);
            if (!ptrVal) return nullptr;
            auto* val = compileExpr(expr.rhs);
            if (!val) return nullptr;

            llvm::Type* pointeeTy = resolveTypeByName(*pointeeTypeName);
            val = coerceToType(val, pointeeTy);
            builder.CreateStore(val, ptrVal);
            return val;
        }

        if (expr.lhs->kind != ExprKind::Identifier) {
            Diag() << "frust: codegen error: assignment to non-identifier\n";
            return nullptr;
        }
        auto it = namedValues.find(expr.lhs->text);
        if (it == namedValues.end() || !llvm::isa<llvm::AllocaInst>(it->second)) {
            Diag() << "frust: codegen error: cannot assign to immutable or unknown variable '" << expr.lhs->text << "'\n";
            return nullptr;
        }
        auto* val = compileExpr(expr.rhs);
        if (!val) return nullptr;
        val = coerceToType(val, llvm::cast<llvm::AllocaInst>(it->second)->getAllocatedType());
        builder.CreateStore(val, it->second);
        return val;
    }

    // `[e1, e2, ..., eN]` -> Vec<N>. A genuine SSA vector value (see
    // resolveType's Vec<N> comment) - no alloca needed, unlike struct
    // literals right below this.
    llvm::Value* compileArrayLiteral(const Expr& expr) {
        if (expr.args.empty()) {
            Diag() << "frust: codegen error: array literal must have at least one element\n";
            return nullptr;
        }

        llvm::Type* elemTy = llvm::Type::getFloatTy(context);
        llvm::Type* vecTy = llvm::FixedVectorType::get(elemTy, static_cast<unsigned>(expr.args.size()));
        llvm::Value* acc = llvm::UndefValue::get(vecTy);

        for (size_t i = 0; i < expr.args.size(); ++i) {
            auto* val = compileExpr(expr.args[i]);
            if (!val) return nullptr;
            val = coerceToType(val, elemTy);
            acc = builder.CreateInsertElement(acc, val, static_cast<uint64_t>(i));
        }
        return acc;
    }

    // v[i] - only vector indexing exists so far (Vec<N>). A compile-time-
    // constant index gets a real bounds check (N is known statically from
    // the vector's LLVM type); a runtime-variable index is not bounds-
    // checked yet - that needs real bounds-check codegen, out of scope here.
    llvm::Value* compileIndex(const Expr& expr) {
        // `v[i]` for a Vector<T> (LANGUAGE_GAPS.md #3) - checked before
        // compiling `base` generically below, same reasoning as
        // compileMethodCall's Vector<T> branch: this only works for a
        // plain named variable (namedValueVectorElementType lookup),
        // same "anchor via a named binding" convention used throughout
        // this file for anything opaque-pointer-typed.
        if (expr.lhs->kind == ExprKind::Identifier) {
            auto vecElemIt = namedValueVectorElementType.find(expr.lhs->text);
            if (vecElemIt != namedValueVectorElementType.end()) {
                llvm::Value* headerPtr = compileExpr(expr.lhs);
                if (!headerPtr) return nullptr;
                llvm::Value* idx = compileExpr(expr.rhs);
                if (!idx) return nullptr;
                llvm::StructType* hdrTy = vectorHeaderType();
                llvm::Type* elemTy = resolveTypeByName(vecElemIt->second);
                llvm::Type* ptrTy = llvm::PointerType::getUnqual(context);
                emitVectorReadBoundsCheck(headerPtr, idx);
                llvm::Value* dataFieldPtr = builder.CreateStructGEP(hdrTy, headerPtr, 0);
                llvm::Value* dataPtr = builder.CreateLoad(ptrTy, dataFieldPtr, "vecdata");
                llvm::Value* elemPtr = builder.CreateGEP(elemTy, dataPtr, idx, "vecelemptr");
                return builder.CreateLoad(elemTy, elemPtr, "vecindex");
            }
        }

        if (expr.lhs->kind == ExprKind::Member) {
            std::string elemTypeName;
            int64_t count = 0;
            if (getArrayTypeInfo(inferMemberFieldType(*expr.lhs), elemTypeName, count)) {
                llvm::Value* dataPtr = compileExpr(expr.lhs);
                if (!dataPtr) return nullptr;
                llvm::Value* idx = compileExpr(expr.rhs);
                if (!idx) return nullptr;
                return compileArrayElementLoad(dataPtr, idx, resolveTypeByName(elemTypeName), count);
            }
        }

        // `a[i]` for an Array<N> -- same "anchor via a named binding"
        // convention as Vector<T> above, but bounds-checked here (unlike
        // Vector<T>'s bracket READ, which LANGUAGE_GAPS.md #3 documents as
        // never having had one). N is a compile-time constant from
        // namedValueArraySize, so the check compares against an immediate,
        // no runtime length load needed the way Vector's write check does.
        if (expr.lhs->kind == ExprKind::Identifier) {
            auto arrSizeIt = namedValueArraySize.find(expr.lhs->text);
            if (arrSizeIt != namedValueArraySize.end()) {
                llvm::Value* dataPtr = compileExpr(expr.lhs);
                if (!dataPtr) return nullptr;
                llvm::Value* idx = compileExpr(expr.rhs);
                if (!idx) return nullptr;

                auto elemTypeIt = namedValueArrayElementType.find(expr.lhs->text);
                llvm::Type* elemTy = elemTypeIt != namedValueArrayElementType.end()
                                          ? resolveTypeByName(elemTypeIt->second)
                                          : llvm::Type::getInt64Ty(context);

                llvm::Type* i64Ty = llvm::Type::getInt64Ty(context);
                llvm::Value* idxOk = builder.CreateAnd(
                    builder.CreateICmpSGE(idx, llvm::ConstantInt::get(i64Ty, 0)),
                    builder.CreateICmpSLT(idx, llvm::ConstantInt::get(i64Ty, arrSizeIt->second)));

                llvm::Function* theFunction = builder.GetInsertBlock()->getParent();
                llvm::BasicBlock* okBB = llvm::BasicBlock::Create(context, "arrayread_ok", theFunction);
                llvm::BasicBlock* panicBB = llvm::BasicBlock::Create(context, "arrayread_oob", theFunction);
                builder.CreateCondBr(idxOk, okBB, panicBB);

                builder.SetInsertPoint(panicBB);
                llvm::Type* ptrTy = llvm::PointerType::getUnqual(context);
                llvm::FunctionCallee printFn = module.getOrInsertFunction("frust_print_str",
                    llvm::FunctionType::get(llvm::Type::getVoidTy(context), {ptrTy}, false));
                llvm::Constant* msgConst = llvm::ConstantDataArray::getString(context, "frust: Array index out of bounds\n");
                auto* msgGlobal = new llvm::GlobalVariable(module, msgConst->getType(), true, llvm::GlobalValue::PrivateLinkage, msgConst, ".array_oob_msg");
                builder.CreateCall(printFn, {msgGlobal});
                llvm::FunctionCallee exitFn = module.getOrInsertFunction("exit", llvm::FunctionType::get(llvm::Type::getVoidTy(context), {llvm::Type::getInt32Ty(context)}, false));
                builder.CreateCall(exitFn, {llvm::ConstantInt::get(llvm::Type::getInt32Ty(context), 1)});
                builder.CreateUnreachable();

                builder.SetInsertPoint(okBB);
                llvm::Value* elemPtr = builder.CreateGEP(elemTy, dataPtr, idx, "arrayelemptr");
                return builder.CreateLoad(elemTy, elemPtr, "arrayindex");
            }
        }

        auto* base = compileExpr(expr.lhs);
        if (!base) return nullptr;

        if (!base->getType()->isVectorTy()) {
            Diag() << "frust: codegen does not support indexing this expression yet\n";
            return nullptr;
        }

        unsigned count = llvm::cast<llvm::FixedVectorType>(base->getType())->getNumElements();
        if (expr.rhs->kind == ExprKind::IntLiteral) {
            int64_t idx = expr.rhs->intValue;
            if (idx < 0 || static_cast<uint64_t>(idx) >= count) {
                Diag() << "frust: codegen error: index " << idx << " out of range for Vec<" << count << ">\n";
                return nullptr;
            }
        }

        auto* indexVal = compileExpr(expr.rhs);
        if (!indexVal) return nullptr;
        return builder.CreateExtractElement(base, indexVal);
    }

    // Shared by compileStructLiteral (stack) and compileHeapStructLiteral
    // (heap) - both just need "given a base pointer already sized for
    // structTy, store each initializer expression into its field slot."
    // Returns false (message already printed) on a real error.
    bool initStructFields(const Expr& expr, const std::string& typeName, llvm::StructType* structTy,
                           std::unordered_map<std::string, int>& fieldIndex, llvm::Value* basePtr) {
        for (auto& init : expr.fields) {
            auto fieldIt = fieldIndex.find(init.name);
            if (fieldIt == fieldIndex.end()) {
                Diag() << "frust: codegen error: struct '" << typeName << "' has no field '" << init.name << "'\n";
                return false;
            }
            // An Array/Vector field owns its value (FrustLang#47): new, a call's result, or an owned binding moved in.
            CollectionType fieldColl;
            const TypeExpr* fieldType = nullptr;
            if (auto typesIt = structFieldTypes.find(typeName); typesIt != structFieldTypes.end()) {
                if (auto ftIt = typesIt->second.find(init.name); ftIt != typesIt->second.end()) fieldType = ftIt->second;
            }
            int fieldIsCollection = collectionTypeOf(fieldType, fieldColl);
            if (fieldIsCollection < 0) return false;
            auto* val = fieldIsCollection == 1
                ? compileOwnedCollectionValue(init.value, fieldColl, "an Array or Vector struct field")
                : compileExpr(init.value);
            if (!val) return false;
            val = coerceToType(val, structTy->getElementType(fieldIt->second));
            llvm::Value* fieldPtr = builder.CreateStructGEP(structTy, basePtr, fieldIt->second);
            builder.CreateStore(val, fieldPtr);
        }
        // Array/Vector fields left out of the literal start empty (null), so freeing the struct frees nothing there.
        if (auto typesIt = structFieldTypes.find(typeName); typesIt != structFieldTypes.end()) {
            for (auto& [fieldName, fieldType] : typesIt->second) {
                if (!fieldType || fieldType->isRawPointer || !isCollectionTypeName(fieldType->name)) continue;
                bool given = false;
                for (auto& init : expr.fields) if (init.name == fieldName) { given = true; break; }
                auto idxIt = fieldIndex.find(fieldName);
                if (given || idxIt == fieldIndex.end()) continue;
                builder.CreateStore(llvm::ConstantPointerNull::get(llvm::PointerType::getUnqual(context)),
                                    builder.CreateStructGEP(structTy, basePtr, idxIt->second));
            }
        }
        // Fields not present in the literal are left uninitialized (no
        // default-value story exists yet) - fine for v1, matches "no
        // validation for scenarios not yet required."
        return true;
    }

    // typeNameOverride: when non-empty, used instead of the literal's
    // own bare path name - the generic-struct-construction path in the
    // Let branch of compileExpr passes the already-monomorphized
    // mangled name here (e.g. "Box<i64>"), since the literal's own
    // syntax (`Box { value: 42 }`) never carries the concrete type
    // arguments itself - LANGUAGE_GAPS.md #4.
    llvm::Value* compileStructLiteral(const Expr& expr, const std::string& typeNameOverride = "") {
        if (typeNameOverride.empty() && expr.pathSegments.empty()) {
            Diag() << "frust: codegen error: struct literal missing a type name\n";
            return nullptr;
        }
        std::string typeName = typeNameOverride.empty() ? expr.pathSegments.front() : typeNameOverride;
        auto typeIt = structTypes.find(typeName);
        if (typeIt == structTypes.end()) {
            Diag() << "frust: codegen error: unknown struct type '" << typeName << "'\n";
            return nullptr;
        }
        llvm::StructType* structTy = typeIt->second;
        auto& fieldIndex = structFieldIndex[typeName];

        // CRITICAL BUG FIX (LANGUAGE_GAPS.md "CRITICAL BUGS", 2026-08-24):
        // this used to stack-alloca in the constructing function's own
        // entry block - fine as long as the literal never left that
        // function, but silently WRONG the instant it did (returned, or
        // stored somewhere that outlives the frame): the pointer became
        // dangling the moment the function returned, and reads through it
        // picked up whatever the now-reused stack slot happened to hold
        // next - not a compile error, just quietly corrupted field data.
        // Confirmed by direct repro: `fn make_point(x,y) -> Point =
        // { Point { x: x, y: y } }` then reading the returned value's
        // fields back wrong (both fields read the SAME garbage value).
        // Every struct in this language is pointer-represented
        // (resolveType: "structs are always passed/held by pointer"), so
        // a bare literal's storage has to genuinely outlive the
        // constructing function to be safe in general - stack allocation
        // can't deliver that. Fixed by mallocing instead (the same
        // no-refcount-header path `own`/`raw` already use via
        // compileHeapStructLiteral below) - matches this project's own
        // stated risk tolerance elsewhere ("worst case is always a LEAK,
        // never a double-free or use-after-free", LANGUAGE_GAPS.md #7):
        // a plain struct literal now behaves exactly like an implicit
        // `own`, at the cost of never being freed (same already-accepted
        // limitation `own` itself has - no auto-free yet, LANGUAGE_GAPS.md
        // #7) rather than risking silent corruption.
        uint64_t payloadSize = module.getDataLayout().getTypeAllocSize(structTy);
        llvm::Value* sizeV = llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), payloadSize);
        llvm::Value* payloadPtr = builder.CreateCall(getMallocFn(), {sizeV});

        if (!initStructFields(expr, typeName, structTy, fieldIndex, payloadPtr)) return nullptr;
        return payloadPtr;
    }

    // `own StructName { ... }` / `raw StructName { ... }` (ExprKind::
    // SmartPtrNew wrapping a StructLiteral) - was entirely unimplemented
    // (fell to compileExpr's generic "unsupported expression kind"
    // error). The gap this closes: a plain struct literal always
    // stack-allocas in the CONSTRUCTING function's own entry block, so a
    // function meant to build-and-return an instance (a constructor) was
    // handing back a dangling pointer the moment it returned - real,
    // silent undefined behavior, not just a missing-feature error,
    // because nothing caught it. `own`/`raw` heap-allocate via malloc
    // instead, so the returned pointer is genuinely valid for as long as
    // the caller wants to keep using it.
    //
    // `own` vs `raw` is purely a documented ownership-discipline
    // DISTINCTION for now, not an enforced one - Frust has no semantic-
    // analysis pass to check "exactly one owner"/"never freed twice"
    // (same pre-existing gap noted throughout this file for struct
    // mutation not being gated on `mut`), so both currently just malloc
    // and return the pointer. `shared` (LANGUAGE_GAPS.md #7) is real:
    // the malloc'd block is a 16-byte { strongCount, weakCount } header
    // immediately followed by the payload, strongCount initialized to 1
    // - the POINTER RETURNED HERE is still just the payload address
    // (header + 16), so every existing struct-field/method-call code
    // path keeps working completely unchanged; only construction/
    // binding/drop needs to know about the header at all (see
    // namedValueSharedType, sharedHeaderPtr, dropSharedLocal). `weak`
    // (this same gap's remaining piece, now done - see compileWeakNew,
    // right below) genuinely needed a DIFFERENT construction path
    // entirely - it never mallocs anything itself, it borrows an
    // EXISTING shared value's header, so it never reaches this
    // function at all (routed separately in compileExpr's own switch).
    // typeNameOverride: see compileStructLiteral's own doc - same
    // reasoning, for `own Box { ... }`/`shared Box { ... }`.
    llvm::Value* compileHeapStructLiteral(const Expr& smartPtrExpr, const std::string& typeNameOverride = "") {
        bool isShared = (smartPtrExpr.smartPtrKind == SmartPtrKind::Shared);
        const Expr* lit = smartPtrExpr.lhs;
        if (!lit || lit->kind != ExprKind::StructLiteral) {
            Diag() << "frust: codegen error: 'own'/'raw'/'shared' currently only wraps a struct literal, e.g. `own Foo { ... }`\n";
            return nullptr;
        }
        if (typeNameOverride.empty() && lit->pathSegments.empty()) {
            Diag() << "frust: codegen error: struct literal missing a type name\n";
            return nullptr;
        }
        std::string typeName = typeNameOverride.empty() ? lit->pathSegments.front() : typeNameOverride;
        auto typeIt = structTypes.find(typeName);
        if (typeIt == structTypes.end()) {
            Diag() << "frust: codegen error: unknown struct type '" << typeName << "'\n";
            return nullptr;
        }
        llvm::StructType* structTy = typeIt->second;
        auto& fieldIndex = structFieldIndex[typeName];

        // shared's header is 16 bytes as of LANGUAGE_GAPS.md #7's weak-
        // pointer work: { i64 strongCount, i64 weakCount } (was just an
        // 8-byte strongCount before `weak` existed) - see sharedHeaderPtr/
        // dropSharedLocal for why weak needs a second count: a weak
        // reference has to be able to read strongCount even after it
        // hits zero (to know upgrade() must fail), so the HEADER block
        // can only be freed once BOTH counts are zero, not just strong.
        uint64_t payloadSize = module.getDataLayout().getTypeAllocSize(structTy);
        uint64_t totalSize = payloadSize + (isShared ? 16 : 0);
        llvm::Value* totalSizeV = llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), totalSize);
        llvm::Value* rawPtr = builder.CreateCall(getMallocFn(), {totalSizeV});

        llvm::Value* payloadPtr = rawPtr;
        if (isShared) {
            llvm::Type* i64Ty = llvm::Type::getInt64Ty(context);
            builder.CreateStore(builder.getInt64(1), rawPtr); // strong count = 1
            llvm::Value* weakCountPtr = builder.CreateConstInBoundsGEP1_64(llvm::Type::getInt8Ty(context), rawPtr, 8);
            builder.CreateStore(llvm::ConstantInt::get(i64Ty, 0), weakCountPtr); // weak count = 0
            payloadPtr = builder.CreateConstInBoundsGEP1_64(llvm::Type::getInt8Ty(context), rawPtr, 16);
        }

        if (!initStructFields(*lit, typeName, structTy, fieldIndex, payloadPtr)) return nullptr;
        return payloadPtr;
    }

    // `weak existing_shared_var` (LANGUAGE_GAPS.md #7's remaining piece)
    // - takes a weak reference to an ALREADY-live shared value,
    // incrementing its header's weakCount. Unlike own/shared/raw (which
    // each construct a FRESH struct literal), weak's own lhs must be an
    // expression that's already a live shared reference - there is
    // nothing to malloc here at all; weak just borrows the SAME
    // header+payload block shared already owns, via the exact same
    // payload pointer (sharedHeaderPtr walks back from it identically
    // either way). Deliberately scoped to a plain identifier for v1 -
    // matches the "named binding" convention used throughout this file
    // for anything opaque-pointer-typed (namedValueStructType,
    // namedValueRawPointeeType, etc.).
    llvm::Value* compileWeakNew(const Expr& smartPtrExpr) {
        const Expr* target = smartPtrExpr.lhs;
        if (!target || target->kind != ExprKind::Identifier) {
            Diag() << "frust: codegen error: 'weak' currently only wraps a plain shared-bound variable, e.g. `weak existing_var`\n";
            return nullptr;
        }
        if (!namedValueSharedType.count(target->text)) {
            Diag() << "frust: codegen error: 'weak " << target->text << "' - '" << target->text << "' is not a shared-bound variable\n";
            return nullptr;
        }
        llvm::Value* payloadPtr = compileExpr(target);
        if (!payloadPtr) return nullptr;

        llvm::Value* headerPtr = sharedHeaderPtr(payloadPtr);
        llvm::Value* weakCountPtr = sharedWeakCountPtr(headerPtr);
        llvm::Type* i64Ty = llvm::Type::getInt64Ty(context);
        llvm::Value* weak = builder.CreateLoad(i64Ty, weakCountPtr, "weakcount");
        llvm::Value* newWeak = builder.CreateAdd(weak, builder.getInt64(1));
        builder.CreateStore(newWeak, weakCountPtr);
        return payloadPtr;
    }

    // `w.upgrade()` on a `weak T` value (LANGUAGE_GAPS.md #7's remaining
    // piece) - returns a real `Option<T>` (`Some(payload)` if the strong
    // count is still > 0, `None` otherwise) rather than EVER handing
    // back a pointer that might already be freed - the entire reason
    // this project's own "real algebraic data types" work (enum/match)
    // had to land before this could. Reuses the EXACT SAME synthesized
    // `Option::Some`/`Option::None` variant-constructor functions
    // ordinary `Option::Some::<T>(v)` source already goes through
    // (synthesizeEnumVariantConstructor) - requires the compiled
    // program to have `enum Option<T> { Some(T), None }` declared
    // somewhere; this pass does not synthesize Option itself, a real,
    // named scope cut (matching this project's "don't build a second
    // competing mechanism" precedent). Only `.upgrade()` is supported -
    // a weak reference has no other methods.
    //
    // Like compileMethodCall's own generic-method dispatch, resolving
    // Option::Some/Option::None here is genuinely reentrant (discovered
    // mid-compilation of whatever function calls .upgrade()) - needs the
    // SAME save/restore compileClosureLiteral/getOrCreateMonomorphizedMethod
    // already use, for the identical reason (compileFunction's
    // unconditional namedValues.clear() would otherwise wipe the
    // caller's own in-progress locals).
    llvm::Value* compileWeakMethodCall(const Expr& expr, const Expr& member, std::string targetTypeName) {
        if (member.text != "upgrade") {
            Diag() << "frust: codegen error: 'weak' has no method '" << member.text << "' - only .upgrade() is supported\n";
            return nullptr;
        }
        if (!expr.args.empty()) {
            Diag() << "frust: codegen error: 'upgrade' takes no arguments\n";
            return nullptr;
        }
        if (!genericEnumTemplates.count("Option")) {
            Diag() << "frust: codegen error: '.upgrade()' needs 'enum Option<T> { Some(T), None }' declared in this program\n";
            return nullptr;
        }

        llvm::Value* payloadPtr = compileExpr(member.lhs);
        if (!payloadPtr) return nullptr;
        llvm::Value* headerPtr = sharedHeaderPtr(payloadPtr);
        llvm::Type* i64Ty = llvm::Type::getInt64Ty(context);
        llvm::Value* strong = builder.CreateLoad(i64Ty, headerPtr, "weakupgrade.strong");
        llvm::Value* isLive = builder.CreateICmpSGT(strong, builder.getInt64(0));

        auto savedIP = builder.saveIP();
        auto savedNamedValues = namedValues;
        auto savedStructType = namedValueStructType;
        auto savedRawPointee = namedValueRawPointeeType;
        auto savedVectorElem = namedValueVectorElementType;
        auto savedArraySize = namedValueArraySize;
        auto savedArrayElem = namedValueArrayElementType;
        auto savedInterfaceType = namedValueInterfaceType;
        auto savedClosureSig = namedValueClosureSignature;
        auto savedSharedType = namedValueSharedType;
        auto savedEnumType = namedValueEnumType;
        auto savedWeakType = namedValueWeakType;
        auto savedSharedScopeStack = sharedScopeStack;
        auto savedLoopSharedScopeDepth = loopSharedScopeDepth;
        auto savedOwnScopeStack = ownScopeStack;
        auto savedLoopOwnScopeDepth = loopOwnScopeDepth;
        llvm::Type* savedRetType = currentFnRetType;
        bool savedBlockTerminated = blockTerminated;

        llvm::Function* someFn = getOrCreateMonomorphizedFunction("Option::Some", {targetTypeName});
        llvm::Function* noneFn = getOrCreateMonomorphizedFunction("Option::None", {targetTypeName});

        builder.restoreIP(savedIP);
        namedValues = savedNamedValues;
        namedValueStructType = savedStructType;
        namedValueRawPointeeType = savedRawPointee;
        namedValueVectorElementType = savedVectorElem;
        namedValueArraySize = savedArraySize;
        namedValueArrayElementType = savedArrayElem;
        namedValueInterfaceType = savedInterfaceType;
        namedValueClosureSignature = savedClosureSig;
        namedValueSharedType = savedSharedType;
        namedValueEnumType = savedEnumType;
        namedValueWeakType = savedWeakType;
        sharedScopeStack = savedSharedScopeStack;
        loopSharedScopeDepth = savedLoopSharedScopeDepth;
        ownScopeStack = savedOwnScopeStack;
        loopOwnScopeDepth = savedLoopOwnScopeDepth;
        currentFnRetType = savedRetType;
        blockTerminated = savedBlockTerminated;

        if (!someFn || !noneFn) {
            Diag() << "frust: codegen error: could not resolve Option::Some/Option::None for '" << targetTypeName << "'\n";
            return nullptr;
        }

        llvm::Function* theFunction = builder.GetInsertBlock()->getParent();
        llvm::BasicBlock* someBB = llvm::BasicBlock::Create(context, "weakupgrade.some", theFunction);
        llvm::BasicBlock* noneBB = llvm::BasicBlock::Create(context, "weakupgrade.none", theFunction);
        llvm::BasicBlock* mergeBB = llvm::BasicBlock::Create(context, "weakupgrade.end", theFunction);
        builder.CreateCondBr(isLive, someBB, noneBB);

        builder.SetInsertPoint(someBB);
        llvm::Value* someResult = builder.CreateCall(someFn, {payloadPtr}, "some");
        builder.CreateBr(mergeBB);
        someBB = builder.GetInsertBlock();

        builder.SetInsertPoint(noneBB);
        llvm::Value* noneResult = builder.CreateCall(noneFn, {}, "none");
        builder.CreateBr(mergeBB);
        noneBB = builder.GetInsertBlock();

        builder.SetInsertPoint(mergeBB);
        llvm::PHINode* phi = builder.CreatePHI(llvm::PointerType::getUnqual(context), 2, "upgraded");
        phi->addIncoming(someResult, someBB);
        phi->addIncoming(noneResult, noneBB);
        return phi;
    }

    // Body codegen for a synthesized `EnumName::VariantName` constructor
    // (see synthesizeEnumVariantConstructor) - same malloc+GEP-by-hand
    // technique compileHeapStructLiteral uses for shared's strong-count
    // header, just tag+payload instead of count+payload. expr.typeAnnotation
    // is the constructor's OWN declared return type (`EnumName` or
    // `EnumName<T,...>`) - resolving it through resolveEnumTypeName here
    // (rather than trusting a name baked in at synthesis time) is what
    // makes this work correctly for a GENERIC enum's constructor too:
    // currentGenericSubstitution is live during this exact call (set by
    // getOrCreateMonomorphizedFunction before compiling this body), so the
    // same resolve call that's a no-op for a plain enum monomorphizes and
    // returns the concrete mangled name for a generic one.
    llvm::Value* compileEnumVariantNew(const Expr& expr) {
        auto enumNameOpt = resolveEnumTypeName(expr.typeAnnotation);
        if (!enumNameOpt) {
            Diag() << "frust: codegen error: could not resolve enum type constructing '" << expr.text << "'\n";
            return nullptr;
        }
        const std::string& enumName = *enumNameOpt;
        auto variantMapIt = enumVariantIndex.find(enumName);
        if (variantMapIt == enumVariantIndex.end()) {
            Diag() << "frust: codegen error: unknown enum type '" << enumName << "'\n";
            return nullptr;
        }
        auto variantIt = variantMapIt->second.find(expr.text);
        if (variantIt == variantMapIt->second.end()) {
            Diag() << "frust: codegen error: '" << enumName << "' has no variant '" << expr.text << "'\n";
            return nullptr;
        }
        int tag = variantIt->second;
        llvm::StructType* payloadTy = enumVariantPayloadType[enumName][expr.text];
        uint64_t payloadSize = enumPayloadSize[enumName];

        llvm::Value* totalSizeV = builder.getInt64(8 + payloadSize);
        llvm::Value* rawPtr = builder.CreateCall(getMallocFn(), {totalSizeV});
        builder.CreateStore(builder.getInt64(tag), rawPtr);
        llvm::Value* payloadPtr = builder.CreateConstInBoundsGEP1_64(llvm::Type::getInt8Ty(context), rawPtr, 8);

        for (size_t i = 0; i < expr.args.size(); ++i) {
            llvm::Value* argVal = compileExpr(expr.args[i]);
            if (!argVal) return nullptr;
            llvm::Value* fieldPtr = builder.CreateStructGEP(payloadTy, payloadPtr, static_cast<unsigned>(i));
            builder.CreateStore(argVal, fieldPtr);
        }
        // Unlike shared's payload-pointer-skips-the-header convention (kept
        // there so ordinary struct-field code stays oblivious to sharedness),
        // an enum's bound VALUE is the BASE pointer, tag at offset 0 -
        // there's no "existing plain-struct-field-access path" to stay
        // compatible with here; compilePatternTest's own tag load/payload
        // GEP (CreateLoad at offset 0, then +8 for payload) is written
        // against exactly this convention.
        return rawPtr;
    }

    llvm::Value* compileMember(const Expr& expr) {
        auto typeName = inferStructTypeName(expr.lhs);
        if (!typeName) {
            // Covers every case out of scope for v1 too: nested-struct
            // fields, struct-returning calls, etc. - falls through to the
            // same "unsupported" signal as before this feature existed.
            Diag() << "frust: codegen does not support this member-access expression yet\n";
            return nullptr;
        }
        auto structIt = structTypes.find(*typeName);
        if (structIt == structTypes.end()) {
            Diag() << "frust: codegen error: unknown struct type '" << *typeName << "'\n";
            return nullptr;
        }
        auto& fieldIndex = structFieldIndex[*typeName];
        auto fieldIt = fieldIndex.find(expr.text);
        if (fieldIt == fieldIndex.end()) {
            Diag() << "frust: codegen error: struct '" << *typeName << "' has no field '" << expr.text << "'\n";
            return nullptr;
        }

        auto* basePtr = compileExpr(expr.lhs);
        if (!basePtr) return nullptr;

        llvm::StructType* structTy = structIt->second;
        llvm::Value* fieldPtr = builder.CreateStructGEP(structTy, basePtr, fieldIt->second);
        return builder.CreateLoad(structTy->getElementType(fieldIt->second), fieldPtr, expr.text);
    }

    // `obj.method(args)` already parses as Call(Member(obj, "method"), args)
    // via the ordinary postfix chain - no grammar changes needed for this
    // shape. What's new is recognizing that pattern here and dispatching it
    // as a method call (base pointer prepended as `self`) instead of the
    // "no such thing as calling a member" error this would otherwise hit.
    llvm::Value* compileMethodCall(const Expr& expr) {
        const Expr& member = *expr.lhs;

        // Interface-typed receiver (a fat pointer, from a `let x:
        // SomeInterface = ...` binding) - genuine dynamic dispatch through
        // the vtable buildVtable emitted, not a static name lookup. Checked
        // first: an interface-typed identifier is never also in
        // namedValueStructType, so this and the static path below are
        // mutually exclusive, not competing.
        if (member.lhs->kind == ExprKind::Identifier) {
            auto ifaceNameIt = namedValueInterfaceType.find(member.lhs->text);
            if (ifaceNameIt != namedValueInterfaceType.end()) {
                return compileInterfaceMethodCall(expr, member, ifaceNameIt->second);
            }
            // Vector<T> (LANGUAGE_GAPS.md #3) - a compiler built-in, not
            // a real user-defined method, checked here for the same
            // reason the interface check above runs first: mutually
            // exclusive membership, not competing priority.
            auto vecElemIt = namedValueVectorElementType.find(member.lhs->text);
            if (vecElemIt != namedValueVectorElementType.end()) {
                return compileVectorMethodCall(expr, member, vecElemIt->second);
            }
            // `weak T` (LANGUAGE_GAPS.md #7) - checked here for the same
            // reason: a weak-bound name is deliberately never in
            // namedValueStructType (inferStructTypeName excludes Weak),
            // so it can only ever reach this special-cased path, never
            // the ordinary struct-method path below - `.upgrade()` is
            // the only thing a weak reference supports.
            auto weakTypeIt = namedValueWeakType.find(member.lhs->text);
            if (weakTypeIt != namedValueWeakType.end()) {
                return compileWeakMethodCall(expr, member, weakTypeIt->second);
            }
        }

        // Enum-typed receivers (LANGUAGE_GAPS.md's generic-impl-methods
        // work - a generic impl method works identically on `impl<T>
        // Option<T> { ... }` as on a generic struct) - checked as a
        // fallback since inferStructTypeName/inferEnumTypeName are
        // mutually exclusive (a concrete type is one or the other, never
        // both).
        auto typeName = inferStructTypeName(member.lhs);
        if (!typeName) typeName = inferEnumTypeName(member.lhs);
        if (!typeName) {
            Diag() << "frust: codegen error: cannot call a method on an expression of unknown struct type\n";
            return nullptr;
        }
        std::string mangled = mangleMethodName(*typeName, member.text);
        llvm::Function* callee = module.getFunction(mangled);
        if (!callee) {
            // Lazily monomorphize a generic impl method the first time
            // it's called on THIS concrete instantiation - mirrors how a
            // generic free function's first turbofish call site triggers
            // its own monomorphization (getOrCreateMonomorphizedFunction).
            std::string base;
            std::vector<std::string> concreteArgs;
            if (splitMonomorphizedName(*typeName, base, concreteArgs)) {
                callee = getOrCreateMonomorphizedMethod(base, member.text, concreteArgs);
            }
        }
        if (!callee || !methods.count(mangled)) {
            Diag() << "frust: codegen error: no such method '" << member.text << "' on struct '" << *typeName << "'\n";
            return nullptr;
        }

        auto* selfPtr = compileExpr(member.lhs);
        if (!selfPtr) return nullptr;

        std::size_t declaredArgCount = callee->arg_size() - 1; // minus the synthetic self param
        if (declaredArgCount != expr.args.size()) {
            Diag() << "frust: codegen error: '" << member.text << "' expects " << declaredArgCount
                       << " argument(s), got " << expr.args.size() << "\n";
            return nullptr;
        }

        auto methodDeclIt = methods.find(mangled);
        const FunctionDecl* methodDecl = (methodDeclIt != methods.end()) ? methodDeclIt->second : nullptr;

        // A monomorphized generic method's FunctionDecl (getOrCreateMonomorphizedMethod)
        // is a SHALLOW copy of its template - `methodDecl->params[i].type`
        // still points at the template's own shared, UNSUBSTITUTED TypeExpr
        // (e.g. bare "T"), and resolving it here (outside the
        // currentGenericSubstitution window that only exists while that
        // method's own body/signature was being compiled) would silently
        // fall through to resolveType's "unknown type" i64 default -
        // numerically harmless for an i64 T, silently WRONG for anything
        // else. coerceArgForParam's interface-typed-parameter handling is
        // still correct either way (resolveInterfaceName(T) legitimately
        // finds nothing, same as it would for any other non-interface
        // type) - only ITS OWN final coerceToType(argVal, resolveType(paramType))
        // fallback is the broken part for a monomorphized receiver, so
        // that's the only piece replaced here, with the callee's own
        // already-compiled (and correctly substituted) LLVM parameter
        // type instead.
        bool isMonomorphizedReceiver = typeName->find('<') != std::string::npos;

        std::vector<llvm::Value*> args;
        args.push_back(selfPtr);
        auto argTypeIt = callee->arg_begin();
        ++argTypeIt; // skip self's type when coercing declared args
        for (size_t i = 0; i < expr.args.size(); ++i) {
            auto* v = compileExpr(expr.args[i]);
            if (!v) return nullptr;
            // methodDecl->params has no self entry either (self is
            // synthetic, added separately - see declareFunctionSignature),
            // so index i lines up directly here too.
            if (methodDecl && i < methodDecl->params.size() && !isMonomorphizedReceiver) {
                v = coerceArgForParam(v, expr.args[i], methodDecl->params[i].type);
            } else if (methodDecl && i < methodDecl->params.size()
                       && resolveInterfaceName(methodDecl->params[i].type)) {
                v = coerceArgForParam(v, expr.args[i], methodDecl->params[i].type);
            } else {
                v = coerceToType(v, argTypeIt->getType());
            }
            if (!v) return nullptr;
            args.push_back(v);
            ++argTypeIt;
        }
        return builder.CreateCall(callee, args, callee->getReturnType()->isVoidTy() ? "" : "calltmp");
    }

    // Genuine dynamic dispatch: `receiver.method(args)` where receiver is a
    // fat pointer { data, vtable } for `interfaceName`. Extracts both
    // words, loads the method's function pointer out of the vtable at its
    // declared index, and calls through it - a real LLVM indirect call
    // (the callee address is a runtime value, not a compile-time-known
    // name), same mechanism compileIndirectCall already uses elsewhere in
    // this file, just with a real, checked FunctionType built from the
    // interface's own declared signature instead of a guessed one.
    llvm::Value* compileInterfaceMethodCall(const Expr& expr, const Expr& member, const std::string& interfaceName) {
        auto ifaceIt = interfaceDecls.find(interfaceName);
        if (ifaceIt == interfaceDecls.end()) {
            Diag() << "frust: codegen internal error: unknown interface '" << interfaceName << "'\n";
            return nullptr;
        }
        InterfaceDecl* iface = ifaceIt->second;

        int methodIndex = -1;
        const InterfaceMethodSig* sig = nullptr;
        for (size_t i = 0; i < iface->methods.size(); ++i) {
            if (iface->methods[i].name == member.text) { methodIndex = static_cast<int>(i); sig = &iface->methods[i]; break; }
        }
        if (!sig) {
            Diag() << "frust: codegen error: interface '" << interfaceName << "' has no method '" << member.text << "'\n";
            return nullptr;
        }
        if (sig->params.size() != expr.args.size()) {
            Diag() << "frust: codegen error: '" << member.text << "' expects " << sig->params.size()
                       << " argument(s), got " << expr.args.size() << "\n";
            return nullptr;
        }

        llvm::Value* fatVal = compileExpr(member.lhs);
        if (!fatVal) return nullptr;
        llvm::Value* dataPtr = builder.CreateExtractValue(fatVal, {0});
        llvm::Value* vtablePtr = builder.CreateExtractValue(fatVal, {1});

        llvm::Type* ptrTy = llvm::PointerType::getUnqual(context);
        llvm::Value* slotPtr = builder.CreateConstInBoundsGEP1_64(ptrTy, vtablePtr, methodIndex);
        llvm::Value* fnPtr = builder.CreateLoad(ptrTy, slotPtr);

        llvm::Type* retTy = sig->returnType ? resolveType(sig->returnType) : llvm::Type::getVoidTy(context);
        std::vector<llvm::Type*> paramTys = {ptrTy}; // self
        for (auto& p : sig->params) paramTys.push_back(resolveType(p.type));
        llvm::FunctionType* fnTy = llvm::FunctionType::get(retTy, paramTys, false);

        std::vector<llvm::Value*> args = {dataPtr};
        for (size_t i = 0; i < expr.args.size(); ++i) {
            llvm::Value* v = compileExpr(expr.args[i]);
            if (!v) return nullptr;
            v = coerceArgForParam(v, expr.args[i], sig->params[i].type);
            if (!v) return nullptr;
            args.push_back(v);
        }
        return builder.CreateCall(fnTy, fnPtr, args, retTy->isVoidTy() ? "" : "ifacecalltmp");
    }

    // Assumes a/b are already-verified same-size vector values.
    llvm::Value* vecDotProduct(llvm::Value* a, llvm::Value* b) {
        unsigned n = llvm::cast<llvm::FixedVectorType>(a->getType())->getNumElements();
        llvm::Value* prod = builder.CreateFMul(a, b);
        llvm::Value* sum = builder.CreateExtractElement(prod, static_cast<uint64_t>(0));
        for (unsigned i = 1; i < n; ++i) {
            sum = builder.CreateFAdd(sum, builder.CreateExtractElement(prod, static_cast<uint64_t>(i)));
        }
        return sum;
    }

    // Assumes v is already a verified vector value.
    llvm::Value* vecLength(llvm::Value* v) {
        llvm::Value* sq = vecDotProduct(v, v);
        llvm::Function* sqrtFn = llvm::Intrinsic::getDeclaration(&module, llvm::Intrinsic::sqrt, {llvm::Type::getFloatTy(context)});
        return builder.CreateCall(sqrtFn, {sq});
    }

    // dot/length/normalize are unconditionally reserved builtin names in
    // v1 (checked here, before the ordinary module.getFunction lookup) -
    // a user-defined function with one of these names is permanently
    // shadowed. Documented tradeoff, not a silent trap.
    llvm::Value* compileVecBuiltinCall(const std::string& name, const Expr& expr) {
        if (name == "dot") {
            if (expr.args.size() != 2) {
                Diag() << "frust: codegen error: dot() expects exactly 2 Vec<N> arguments\n";
                return nullptr;
            }
            auto* a = compileExpr(expr.args[0]);
            auto* b = compileExpr(expr.args[1]);
            if (!a || !b) return nullptr;
            if (!a->getType()->isVectorTy() || !b->getType()->isVectorTy()) {
                Diag() << "frust: codegen error: dot() expects two Vec<N> arguments\n";
                return nullptr;
            }
            unsigned na = llvm::cast<llvm::FixedVectorType>(a->getType())->getNumElements();
            unsigned nb = llvm::cast<llvm::FixedVectorType>(b->getType())->getNumElements();
            if (na != nb) {
                Diag() << "frust: codegen error: dot() between Vec<" << na << "> and Vec<" << nb << "> - sizes must match\n";
                return nullptr;
            }
            return vecDotProduct(a, b);
        }
        if (name == "length") {
            if (expr.args.size() != 1) {
                Diag() << "frust: codegen error: length() expects exactly 1 Vec<N> argument\n";
                return nullptr;
            }
            auto* v = compileExpr(expr.args[0]);
            if (!v || !v->getType()->isVectorTy()) {
                Diag() << "frust: codegen error: length() expects a Vec<N> argument\n";
                return nullptr;
            }
            return vecLength(v);
        }
        // name == "normalize"
        if (expr.args.size() != 1) {
            Diag() << "frust: codegen error: normalize() expects exactly 1 Vec<N> argument\n";
            return nullptr;
        }
        auto* v = compileExpr(expr.args[0]);
        if (!v || !v->getType()->isVectorTy()) {
            Diag() << "frust: codegen error: normalize() expects a Vec<N> argument\n";
            return nullptr;
        }
        llvm::Value* len = vecLength(v);
        unsigned n = llvm::cast<llvm::FixedVectorType>(v->getType())->getNumElements();
        llvm::Value* splat = builder.CreateVectorSplat(n, len);
        return builder.CreateFDiv(v, splat, "normalizetmp");
    }

    // ---- Text comparison (LANGUAGE_GAPS: `==` on a String compared addresses, never contents) ----
    //
    // A String is a null-terminated i8*, and two equal texts sit at different addresses, so comparing text means walking the
    // characters. The text_* functions below are compiler built-ins whose bodies are emitted into the module as small
    // internal helpers (no C library call, so nothing to resolve at link time). A null String is treated as "". Comparison is
    // by byte; the ignore-case forms fold only the ASCII letters A-Z.
    static bool isTextBuiltinName(const std::string& n) {
        return n == "text_equals" || n == "text_equals_ignore_case" || n == "text_compare" || n == "text_length"
            || n == "text_starts_with" || n == "text_ends_with" || n == "text_contains";
    }

    // Emits `body` as the definition of an internal helper the first time it is asked for.
    llvm::Function* getTextHelper(const char* name, llvm::Type* result, std::vector<llvm::Type*> params,
                                  const std::function<void(llvm::Function*)>& body) {
        if (auto* existing = module.getFunction(name)) return existing;
        auto* fn = llvm::Function::Create(llvm::FunctionType::get(result, params, false), llvm::Function::InternalLinkage, name, &module);
        llvm::IRBuilderBase::InsertPointGuard guard(builder);   // this may be emitted in the middle of another function
        body(fn);
        return fn;
    }

    llvm::Value* textOrEmpty(llvm::Value* p) {
        return builder.CreateSelect(builder.CreateIsNull(p), builder.CreateGlobalString("", "frust_empty_text"), p);
    }

    llvm::Function* getTextLengthFn() {
        llvm::Type* i8Ty = llvm::Type::getInt8Ty(context);
        llvm::Type* i64Ty = llvm::Type::getInt64Ty(context);
        llvm::Type* ptrTy = llvm::PointerType::getUnqual(context);
        return getTextHelper("frust_text_length", i64Ty, {ptrTy}, [&](llvm::Function* fn) {
            auto* entry = llvm::BasicBlock::Create(context, "entry", fn);
            auto* loop = llvm::BasicBlock::Create(context, "loop", fn);
            auto* step = llvm::BasicBlock::Create(context, "step", fn);
            auto* done = llvm::BasicBlock::Create(context, "done", fn);
            builder.SetInsertPoint(entry);
            llvm::Value* p = textOrEmpty(fn->getArg(0));
            builder.CreateBr(loop);
            builder.SetInsertPoint(loop);
            auto* i = builder.CreatePHI(i64Ty, 2, "i");
            i->addIncoming(builder.getInt64(0), entry);
            llvm::Value* c = builder.CreateLoad(i8Ty, builder.CreateGEP(i8Ty, p, i));
            builder.CreateCondBr(builder.CreateICmpEQ(c, builder.getInt8(0)), done, step);
            builder.SetInsertPoint(step);
            auto* next = builder.CreateAdd(i, builder.getInt64(1));
            i->addIncoming(next, step);
            builder.CreateBr(loop);
            builder.SetInsertPoint(done);
            builder.CreateRet(i);
        });
    }

    // (a, b, fold) -> -1, 0 or 1: the first differing byte decides, unsigned; a text that is a prefix of the other is smaller.
    llvm::Function* getTextCompareFn() {
        llvm::Type* i1Ty = llvm::Type::getInt1Ty(context);
        llvm::Type* i8Ty = llvm::Type::getInt8Ty(context);
        llvm::Type* i64Ty = llvm::Type::getInt64Ty(context);
        llvm::Type* ptrTy = llvm::PointerType::getUnqual(context);
        return getTextHelper("frust_text_compare", i64Ty, {ptrTy, ptrTy, i1Ty}, [&](llvm::Function* fn) {
            auto* entry = llvm::BasicBlock::Create(context, "entry", fn);
            auto* loop = llvm::BasicBlock::Create(context, "loop", fn);
            auto* checkEnd = llvm::BasicBlock::Create(context, "checkend", fn);
            auto* step = llvm::BasicBlock::Create(context, "step", fn);
            auto* differ = llvm::BasicBlock::Create(context, "differ", fn);
            auto* equal = llvm::BasicBlock::Create(context, "equal", fn);
            builder.SetInsertPoint(entry);
            llvm::Value* a = textOrEmpty(fn->getArg(0));
            llvm::Value* b = textOrEmpty(fn->getArg(1));
            llvm::Value* fold = fn->getArg(2);
            builder.CreateBr(loop);
            builder.SetInsertPoint(loop);
            auto* i = builder.CreatePHI(i64Ty, 2, "i");
            i->addIncoming(builder.getInt64(0), entry);
            auto lower = [&](llvm::Value* c) {
                llvm::Value* isUpper = builder.CreateAnd(builder.CreateICmpUGE(c, builder.getInt8('A')), builder.CreateICmpULE(c, builder.getInt8('Z')));
                llvm::Value* lowered = builder.CreateSelect(isUpper, builder.CreateAdd(c, builder.getInt8('a' - 'A')), c);
                return builder.CreateSelect(fold, lowered, c);
            };
            llvm::Value* ca = lower(builder.CreateLoad(i8Ty, builder.CreateGEP(i8Ty, a, i)));
            llvm::Value* cb = lower(builder.CreateLoad(i8Ty, builder.CreateGEP(i8Ty, b, i)));
            builder.CreateCondBr(builder.CreateICmpNE(ca, cb), differ, checkEnd);
            builder.SetInsertPoint(checkEnd);
            builder.CreateCondBr(builder.CreateICmpEQ(ca, builder.getInt8(0)), equal, step);
            builder.SetInsertPoint(step);
            i->addIncoming(builder.CreateAdd(i, builder.getInt64(1)), step);
            builder.CreateBr(loop);
            builder.SetInsertPoint(differ);
            builder.CreateRet(builder.CreateSelect(builder.CreateICmpULT(ca, cb), builder.getInt64(-1), builder.getInt64(1)));
            builder.SetInsertPoint(equal);
            builder.CreateRet(builder.getInt64(0));
        });
    }

    // (a, b) -> true if `a` begins with `b`.
    llvm::Function* getTextStartsWithFn() {
        llvm::Type* i1Ty = llvm::Type::getInt1Ty(context);
        llvm::Type* i8Ty = llvm::Type::getInt8Ty(context);
        llvm::Type* i64Ty = llvm::Type::getInt64Ty(context);
        llvm::Type* ptrTy = llvm::PointerType::getUnqual(context);
        return getTextHelper("frust_text_starts_with", i1Ty, {ptrTy, ptrTy}, [&](llvm::Function* fn) {
            auto* entry = llvm::BasicBlock::Create(context, "entry", fn);
            auto* loop = llvm::BasicBlock::Create(context, "loop", fn);
            auto* checkA = llvm::BasicBlock::Create(context, "checka", fn);
            auto* step = llvm::BasicBlock::Create(context, "step", fn);
            auto* yes = llvm::BasicBlock::Create(context, "yes", fn);
            auto* no = llvm::BasicBlock::Create(context, "no", fn);
            builder.SetInsertPoint(entry);
            llvm::Value* a = textOrEmpty(fn->getArg(0));
            llvm::Value* b = textOrEmpty(fn->getArg(1));
            builder.CreateBr(loop);
            builder.SetInsertPoint(loop);
            auto* i = builder.CreatePHI(i64Ty, 2, "i");
            i->addIncoming(builder.getInt64(0), entry);
            llvm::Value* cb = builder.CreateLoad(i8Ty, builder.CreateGEP(i8Ty, b, i));
            builder.CreateCondBr(builder.CreateICmpEQ(cb, builder.getInt8(0)), yes, checkA);
            builder.SetInsertPoint(checkA);
            llvm::Value* ca = builder.CreateLoad(i8Ty, builder.CreateGEP(i8Ty, a, i));
            builder.CreateCondBr(builder.CreateICmpEQ(ca, cb), step, no);
            builder.SetInsertPoint(step);
            i->addIncoming(builder.CreateAdd(i, builder.getInt64(1)), step);
            builder.CreateBr(loop);
            builder.SetInsertPoint(yes);
            builder.CreateRet(builder.getInt1(true));
            builder.SetInsertPoint(no);
            builder.CreateRet(builder.getInt1(false));
        });
    }

    // (a, b) -> true if `b` appears anywhere in `a` (an empty `b` is found everywhere).
    llvm::Function* getTextContainsFn() {
        llvm::Type* i1Ty = llvm::Type::getInt1Ty(context);
        llvm::Type* i8Ty = llvm::Type::getInt8Ty(context);
        llvm::Type* ptrTy = llvm::PointerType::getUnqual(context);
        llvm::Function* startsWith = getTextStartsWithFn();
        return getTextHelper("frust_text_contains", i1Ty, {ptrTy, ptrTy}, [&](llvm::Function* fn) {
            auto* entry = llvm::BasicBlock::Create(context, "entry", fn);
            auto* loop = llvm::BasicBlock::Create(context, "loop", fn);
            auto* checkEnd = llvm::BasicBlock::Create(context, "checkend", fn);
            auto* step = llvm::BasicBlock::Create(context, "step", fn);
            auto* yes = llvm::BasicBlock::Create(context, "yes", fn);
            auto* no = llvm::BasicBlock::Create(context, "no", fn);
            builder.SetInsertPoint(entry);
            llvm::Value* a = textOrEmpty(fn->getArg(0));
            llvm::Value* b = textOrEmpty(fn->getArg(1));
            builder.CreateBr(loop);
            builder.SetInsertPoint(loop);
            auto* p = builder.CreatePHI(ptrTy, 2, "p");
            p->addIncoming(a, entry);
            builder.CreateCondBr(builder.CreateCall(startsWith, {p, b}), yes, checkEnd);
            builder.SetInsertPoint(checkEnd);
            llvm::Value* c = builder.CreateLoad(i8Ty, p);
            builder.CreateCondBr(builder.CreateICmpEQ(c, builder.getInt8(0)), no, step);
            builder.SetInsertPoint(step);
            p->addIncoming(builder.CreateGEP(i8Ty, p, builder.getInt64(1)), step);
            builder.CreateBr(loop);
            builder.SetInsertPoint(yes);
            builder.CreateRet(builder.getInt1(true));
            builder.SetInsertPoint(no);
            builder.CreateRet(builder.getInt1(false));
        });
    }

    llvm::Value* compileTextBuiltinCall(const std::string& name, const Expr& expr) {
        const size_t wanted = name == "text_length" ? 1 : 2;
        if (expr.args.size() != wanted) {
            Diag() << "frust: codegen error: '" << name << "' takes " << wanted << " argument(s), got " << expr.args.size() << "\n";
            hadCodegenError = true;
            return nullptr;
        }
        std::vector<llvm::Value*> args;
        for (auto* a : expr.args) {
            llvm::Value* v = compileExpr(a);
            if (!v) return nullptr;
            if (!v->getType()->isPointerTy()) {
                Diag() << "frust: codegen error: '" << name << "' works on text (String), not a number\n";
                hadCodegenError = true;
                return nullptr;
            }
            args.push_back(v);
        }

        llvm::Type* i8Ty = llvm::Type::getInt8Ty(context);
        llvm::Type* i64Ty = llvm::Type::getInt64Ty(context);
        if (name == "text_length") return builder.CreateCall(getTextLengthFn(), {args[0]}, "textlen");
        if (name == "text_compare") return builder.CreateCall(getTextCompareFn(), {args[0], args[1], builder.getInt1(false)}, "textcmp");
        if (name == "text_equals" || name == "text_equals_ignore_case") {
            llvm::Value* r = builder.CreateCall(getTextCompareFn(), {args[0], args[1], builder.getInt1(name == "text_equals_ignore_case")}, "textcmp");
            return builder.CreateICmpEQ(r, builder.getInt64(0), "texteq");
        }
        if (name == "text_starts_with") return builder.CreateCall(getTextStartsWithFn(), {args[0], args[1]}, "textstarts");
        if (name == "text_contains") return builder.CreateCall(getTextContainsFn(), {args[0], args[1]}, "textcontains");

        // text_ends_with: compare the tail of `a`, as long as `a` is at least as long as `b`.
        llvm::Value* la = builder.CreateCall(getTextLengthFn(), {args[0]});
        llvm::Value* lb = builder.CreateCall(getTextLengthFn(), {args[1]});
        llvm::Value* longEnough = builder.CreateICmpUGE(la, lb);
        llvm::Value* offset = builder.CreateSelect(longEnough, builder.CreateSub(la, lb), builder.getInt64(0));
        llvm::Value* tail = builder.CreateGEP(i8Ty, args[0], offset);
        llvm::Value* same = builder.CreateICmpEQ(builder.CreateCall(getTextCompareFn(), {tail, args[1], builder.getInt1(false)}), builder.getInt64(0));
        (void) i64Ty;
        return builder.CreateAnd(longEnough, same, "textends");
    }

    llvm::Value* compileCall(const Expr& expr) {
        if (expr.lhs->kind == ExprKind::Member) return compileMethodCall(expr);

        // A closure-typed name (LANGUAGE_GAPS.md #6) - checked before
        // module.getFunction()/compileIndirectCall's generic dispatch
        // below, since a closure value is a fat pointer { ptr code, ptr
        // env }, not the plain single `ptr` callee compileIndirectCall
        // assumes. Uses the real signature recorded at the closure's
        // `let`-binding site (namedValueClosureSignature) instead of
        // compileIndirectCall's hardcoded-i64-return convention.
        if (expr.lhs->kind == ExprKind::Identifier) {
            auto sigIt = namedValueClosureSignature.find(expr.lhs->text);
            if (sigIt != namedValueClosureSignature.end()) {
                return compileClosureCall(expr, expr.lhs->text, sigIt->second);
            }
        }

        std::string targetName;
        if (expr.lhs->kind == ExprKind::Identifier) {
            targetName = expr.lhs->text;
            if (targetName == "dot" || targetName == "length" || targetName == "normalize") {
                return compileVecBuiltinCall(targetName, expr);
            }
            if (targetName == "call_i64" || targetName == "call_f64" || targetName == "call_bool" || targetName == "call_str") {
                return compileTypedIndirectCall(targetName, expr);
            }
            if (isTextBuiltinName(targetName) && !module.getFunction(targetName)) {
                return compileTextBuiltinCall(targetName, expr);
            }
        } else if (expr.lhs->kind == ExprKind::Path) {
            targetName = expr.lhs->pathSegments.front();
            for (size_t i = 1; i < expr.lhs->pathSegments.size(); ++i) targetName += "::" + expr.lhs->pathSegments[i];
        } else {
            // Not a bare name/path - the callee is some other expression
            // (e.g. a local holding a function value received as a
            // parameter or loaded from a buffer). Try it as an indirect
            // call rather than rejecting outright.
            return compileIndirectCall(expr);
        }

        // Explicit-generic-arg call (`identity::<i64>(5)`,
        // `Result::ok::<i64,String>(v)` - LANGUAGE_GAPS.md #4's
        // remaining piece). The monomorphized clone was already built
        // by compileProgram's Pass 1.5 pre-scan (never lazily here -
        // getOrCreateMonomorphizedFunction isn't reentrant-safe against
        // running mid-compilation of another function's body); a lookup
        // miss means either a nested generic-in-generic call (a real,
        // named, unscanned limitation) or a genuine unknown function.
        if (!expr.lhs->explicitGenericArgs.empty() && genericFunctionTemplates.count(targetName)) {
            std::vector<std::string> concreteArgNames;
            for (auto& arg : expr.lhs->explicitGenericArgs) {
                if (arg.isIntConst || !arg.type) {
                    Diag() << "frust: codegen error: '" << targetName << "'s explicit type arguments must be types, not integers\n";
                    return nullptr;
                }
                concreteArgNames.push_back(arg.type->name);
            }
            std::string mangled = monomorphizedStructName(targetName, concreteArgNames);
            llvm::Function* monoCallee = module.getFunction(mangled);
            if (!monoCallee) {
                Diag() << "frust: codegen error: '" << mangled << "' was never monomorphized - a generic "
                           << "function calling another explicit-generic-arg function from its own body "
                           << "isn't supported yet\n";
                return nullptr;
            }
            if (monoCallee->arg_size() != expr.args.size()) {
                Diag() << "frust: codegen error: '" << mangled << "' expects " << monoCallee->arg_size()
                           << " argument(s), got " << expr.args.size() << "\n";
                return nullptr;
            }
            std::vector<llvm::Value*> args;
            auto argTypeIt = monoCallee->arg_begin();
            for (auto* a : expr.args) {
                auto* v = compileExpr(a);
                if (!v) return nullptr;
                v = coerceToType(v, argTypeIt->getType());
                if (!v) return nullptr;
                args.push_back(v);
                ++argTypeIt;
            }
            return builder.CreateCall(monoCallee, args, monoCallee->getReturnType()->isVoidTy() ? "" : "calltmp");
        }

        llvm::Function* callee = module.getFunction(targetName);
        if (!callee) {
            // Not a known top-level function - if it's a local/param
            // (e.g. a String-typed variable holding a function's address,
            // via the ExprKind::Identifier address-of-decay above), try an
            // indirect call before giving up.
            if (namedValues.count(targetName)) {
                return compileIndirectCall(expr);
            }
            Diag() << "frust: codegen error: unknown function '" << targetName << "'\n";
            hadCodegenError = true;
            return nullptr;
        }
        if (callee->arg_size() != expr.args.size()) {
            Diag() << "frust: codegen error: '" << expr.lhs->text << "' expects " << callee->arg_size()
                       << " argument(s), got " << expr.args.size() << "\n";
            return nullptr;
        }

        auto declIt = functionDeclsByName.find(targetName);
        const FunctionDecl* targetDecl = (declIt != functionDeclsByName.end()) ? declIt->second : nullptr;

        std::vector<llvm::Value*> args;
        auto argTypeIt = callee->arg_begin();
        for (size_t i = 0; i < expr.args.size(); ++i) {
            auto* v = compileExpr(expr.args[i]);
            if (!v) return nullptr;
            // targetDecl->params has no synthetic self entry for a free
            // function, so index i lines up directly - unlike
            // compileMethodCall's args[0]=self offset.
            if (targetDecl && i < targetDecl->params.size()) {
                v = coerceArgForParam(v, expr.args[i], targetDecl->params[i].type);
            } else {
                v = coerceToType(v, argTypeIt->getType());
            }
            if (!v) return nullptr;
            args.push_back(v);
            ++argTypeIt;
        }
        return builder.CreateCall(callee, args, callee->getReturnType()->isVoidTy() ? "" : "calltmp");
    }

    // Calling a function VALUE (not a statically-known name) - the
    // companion to ExprKind::Identifier's address-of decay, which lets a
    // Frust function's address be stored/passed around but not, until
    // this, called back. LLVM's opaque pointers carry no signature info,
    // so there's no way to recover the real callee's exact parameter/
    // return types from the pointer alone - this builds a FunctionType
    // from what's actually known at the call site (each argument's own
    // compiled type) and a fixed v1 convention for the part that isn't
    // knowable: an indirectly-called function via bare `f(args)` syntax
    // always returns i64. That's not arbitrary - every worker-style
    // function in this pod (task.fr, thread.fr's spawn target
    // convention) already returns i64 for exactly this reason. A bare
    // indirect call to something that returns f64/bool/String will
    // read/interpret garbage - for that, use the explicit
    // call_f64/call_bool/call_str forms below instead. Real return-type
    // *inference* through a value (e.g. from a `let x: f64 = ...`
    // binding's declared type) would need threading an expected-type
    // hint through compileExpr's Block/Let/If/Return cases broadly -
    // deliberately not done: explicit call_TYPE forms are lower-risk
    // (purely additive, zero chance of changing what already-verified
    // code compiles to) and match this language's existing "nothing is
    // inferred, everything explicit" character.
    // Calling a closure-typed value: unpack the fat pointer built by
    // compileClosureLiteral ({ ptr code, ptr env }) and call code(env,
    // args...) using the REAL param/return types recorded at the
    // closure's `let`-binding site - not compileIndirectCall's generic
    // plain-pointer-callee, hardcoded-i64-return assumption, which would
    // misinterpret a 2-word fat-pointer aggregate as a bare callee
    // address entirely.
    llvm::Value* compileClosureCall(const Expr& expr, const std::string& name, const ClosureSignature& sig) {
        llvm::Value* fat = compileExpr(expr.lhs);
        if (!fat) return nullptr;
        if (expr.args.size() != sig.paramTypes.size()) {
            Diag() << "frust: codegen error: closure '" << name << "' expects " << sig.paramTypes.size()
                       << " argument(s), got " << expr.args.size() << "\n";
            return nullptr;
        }

        llvm::Value* codePtr = builder.CreateExtractValue(fat, {0}, "closure.code");
        llvm::Value* envPtr = builder.CreateExtractValue(fat, {1}, "closure.env");

        std::vector<llvm::Value*> args;
        args.push_back(envPtr);
        std::vector<llvm::Type*> trampolineParamTypes;
        trampolineParamTypes.push_back(llvm::PointerType::getUnqual(context));
        for (size_t i = 0; i < expr.args.size(); ++i) {
            llvm::Value* v = compileExpr(expr.args[i]);
            if (!v) return nullptr;
            v = coerceToType(v, sig.paramTypes[i]);
            if (!v) return nullptr;
            args.push_back(v);
            trampolineParamTypes.push_back(sig.paramTypes[i]);
        }

        llvm::FunctionType* fnTy = llvm::FunctionType::get(sig.returnType, trampolineParamTypes, false);
        return builder.CreateCall(fnTy, codePtr, args, sig.returnType->isVoidTy() ? "" : "closurecalltmp");
    }

    llvm::Value* compileIndirectCall(const Expr& expr) {
        llvm::Value* calleeVal = compileExpr(expr.lhs);
        if (!calleeVal) return nullptr;

        std::vector<llvm::Value*> args;
        std::vector<llvm::Type*> argTypes;
        for (auto* a : expr.args) {
            auto* v = compileExpr(a);
            if (!v) return nullptr;
            args.push_back(v);
            argTypes.push_back(v->getType());
        }

        llvm::FunctionType* fnTy = llvm::FunctionType::get(llvm::Type::getInt64Ty(context), argTypes, false);
        return builder.CreateCall(fnTy, calleeVal, args, "indirectcalltmp");
    }

    // The explicit, typed sibling of compileIndirectCall - opt in with
    // call_i64/call_f64/call_bool/call_str(fn_value, args...) when the
    // callee doesn't return i64. expr.args[0] is the function value;
    // the rest are the real arguments passed through to it.
    llvm::Value* compileTypedIndirectCall(const std::string& builtinName, const Expr& expr) {
        if (expr.args.empty()) {
            Diag() << "frust: codegen error: " << builtinName << "() needs a function value as its first argument\n";
            return nullptr;
        }
        llvm::Value* calleeVal = compileExpr(expr.args[0]);
        if (!calleeVal) return nullptr;

        std::vector<llvm::Value*> args;
        std::vector<llvm::Type*> argTypes;
        for (size_t i = 1; i < expr.args.size(); ++i) {
            auto* v = compileExpr(expr.args[i]);
            if (!v) return nullptr;
            args.push_back(v);
            argTypes.push_back(v->getType());
        }

        llvm::Type* retTy;
        if (builtinName == "call_f64") retTy = llvm::Type::getDoubleTy(context);
        else if (builtinName == "call_bool") retTy = llvm::Type::getInt1Ty(context);
        else if (builtinName == "call_str") retTy = llvm::PointerType::getUnqual(context);
        else retTy = llvm::Type::getInt64Ty(context); // call_i64

        llvm::FunctionType* fnTy = llvm::FunctionType::get(retTy, argTypes, false);
        return builder.CreateCall(fnTy, calleeVal, args, "typedindirectcalltmp");
    }

    llvm::Value* compileIf(const Expr& expr) {
        llvm::Value* condV = compileExpr(expr.condExpr);
        if (!condV) return nullptr;
        
        // Convert condition to bool (i1)
        if (condV->getType()->isFloatingPointTy()) {
            condV = builder.CreateFCmpONE(condV, llvm::ConstantFP::get(context, llvm::APFloat(0.0)), "ifcond");
        } else if (condV->getType()->isIntegerTy() && condV->getType()->getIntegerBitWidth() != 1) {
            condV = builder.CreateICmpNE(condV, llvm::ConstantInt::get(condV->getType(), 0), "ifcond");
        }

        llvm::Function* theFunction = builder.GetInsertBlock()->getParent();
        
        llvm::BasicBlock* thenBB = llvm::BasicBlock::Create(context, "then", theFunction);
        llvm::BasicBlock* elseBB = llvm::BasicBlock::Create(context, "else");
        llvm::BasicBlock* mergeBB = llvm::BasicBlock::Create(context, "ifcont");
        
        bool hasElse = expr.elseExpr != nullptr;
        builder.CreateCondBr(condV, thenBB, hasElse ? elseBB : mergeBB);
        
        // A collection moved in either branch is moved after the if (FrustLang#47; the slot itself says at run time).
        auto movedBefore = movedCollectionSlots;
        std::set<llvm::AllocaInst*> movedAfter;

        // Emit Then Block
        builder.SetInsertPoint(thenBB);
        llvm::Value* thenV = compileExpr(expr.lhs);
        if (!thenV) return nullptr;
        
        bool thenTerminated = blockTerminated;
        if (!thenTerminated) movedAfter.insert(movedCollectionSlots.begin(), movedCollectionSlots.end());
        movedCollectionSlots = movedBefore;
        if (!thenTerminated) builder.CreateBr(mergeBB);
        thenBB = builder.GetInsertBlock();
        blockTerminated = false;
        
        llvm::Value* elseV = nullptr;
        bool elseTerminated = false;
        if (hasElse) {
            theFunction->insert(theFunction->end(), elseBB);
            builder.SetInsertPoint(elseBB);
            elseV = compileExpr(expr.elseExpr);
            if (!elseV) return nullptr;
            
            elseTerminated = blockTerminated;
            if (!elseTerminated) builder.CreateBr(mergeBB);
            elseBB = builder.GetInsertBlock();
            blockTerminated = false;
            if (!elseTerminated) movedAfter.insert(movedCollectionSlots.begin(), movedCollectionSlots.end());
        } else {
            movedAfter.insert(movedBefore.begin(), movedBefore.end());
        }
        movedCollectionSlots = (thenTerminated && (!hasElse || elseTerminated)) ? movedBefore : movedAfter;
        
        theFunction->insert(theFunction->end(), mergeBB);
        builder.SetInsertPoint(mergeBB);
        if (thenTerminated && hasElse && elseTerminated) {
            builder.CreateUnreachable();
            blockTerminated = true;
            return llvm::ConstantInt::getTrue(context); // Unreachable dummy value
        }
        
        if (!hasElse || !thenV->getType()->isFirstClassType() || !elseV->getType()->isFirstClassType()) {
            return llvm::ConstantInt::getTrue(context); // Dummy void-like value
        }
        
        if (thenTerminated) return elseV;
        if (elseTerminated) return thenV;
        
        llvm::Type* mergeType = thenV->getType();
        if (thenV->getType() != elseV->getType()) {
            // Need coercion
            if (thenV->getType()->isFloatingPointTy() || elseV->getType()->isFloatingPointTy()) {
                mergeType = llvm::Type::getDoubleTy(context);
            } else {
                unsigned lw = thenV->getType()->getIntegerBitWidth();
                unsigned rw = elseV->getType()->getIntegerBitWidth();
                mergeType = lw > rw ? thenV->getType() : elseV->getType();
            }
            builder.SetInsertPoint(thenBB->getTerminator());
            thenV = coerceToType(thenV, mergeType);
            builder.SetInsertPoint(elseBB->getTerminator());
            elseV = coerceToType(elseV, mergeType);
            builder.SetInsertPoint(mergeBB);
        }
        
        llvm::PHINode* phi = builder.CreatePHI(mergeType, 2, "iftmp");
        phi->addIncoming(thenV, thenBB);
        phi->addIncoming(elseV, elseBB);
        if (!mergeBranchTemps(phi, {thenV, elseV})) return nullptr;
        return phi;
    }

    // Recursive pattern-match codegen (LANGUAGE_GAPS.md's algebraic-data-
    // types work) - a chain of tag/literal/binding checks, deliberately
    // NOT a flat LLVM switch: a single switch can't express nested sub-
    // pattern checks the way this needs to (`Node::Pair(Node::Leaf(Shape::
    // Circle(r)), _)` only tests the inner Shape/Circle check AFTER the
    // outer Pair/Leaf checks already succeeded - genuinely sequential,
    // short-circuit control flow, not a flat dispatch table). Returns
    // false only on a genuine COMPILE error (unsupported pattern kind,
    // unknown variant, wrong argument count) - a runtime pattern mismatch
    // is not a compile error, it's the normal CondBr-to-onFailure path.
    // onSuccess binds this pattern's names into namedValues directly (the
    // caller - compileMatch - saves/restores namedValues around the WHOLE
    // arm, same per-arm scoping item #10's Block fix already established,
    // reapplied here since an arm's body isn't always itself a `{ }` block).
    bool compilePatternTest(const Pattern* pattern, llvm::Value* value,
                             const std::optional<std::string>& enumTypeName,
                             llvm::BasicBlock* onSuccess, llvm::BasicBlock* onFailure,
                             llvm::Function* currentFn,
                             const std::optional<std::string>& structTypeName = std::nullopt) {
        switch (pattern->kind) {
            case PatternKind::Wildcard: {
                builder.CreateBr(onSuccess);
                return true;
            }
            case PatternKind::Binding: {
                namedValues[pattern->text] = value;
                // `value`'s static type, if known - what lets a bound
                // payload variable (`Option::Some(f) => f.v`) be field-
                // accessed or re-matched, not just passed around opaquely.
                if (structTypeName) namedValueStructType[pattern->text] = *structTypeName;
                else if (enumTypeName) namedValueEnumType[pattern->text] = *enumTypeName;
                builder.CreateBr(onSuccess);
                return true;
            }
            case PatternKind::IntLiteral: {
                llvm::Value* cmp = value->getType()->isIntegerTy()
                    ? builder.CreateICmpEQ(value, llvm::ConstantInt::get(value->getType(), static_cast<uint64_t>(pattern->intValue), true))
                    : llvm::ConstantInt::getFalse(context);
                builder.CreateCondBr(cmp, onSuccess, onFailure);
                return true;
            }
            case PatternKind::FloatLiteral: {
                llvm::Value* cmp = value->getType()->isFloatingPointTy()
                    ? builder.CreateFCmpOEQ(value, llvm::ConstantFP::get(value->getType(), pattern->floatValue))
                    : llvm::ConstantInt::getFalse(context);
                builder.CreateCondBr(cmp, onSuccess, onFailure);
                return true;
            }
            case PatternKind::BoolLiteral: {
                llvm::Value* cmp = builder.CreateICmpEQ(value, builder.getInt1(pattern->boolValue));
                builder.CreateCondBr(cmp, onSuccess, onFailure);
                return true;
            }
            case PatternKind::StringLiteral: {
                // Real gap, not silently wrong: this language's own `==`
                // already only does POINTER comparison for String (see
                // compileBinary's Eq case) - reusing that here would make
                // a string pattern silently never match (a freshly
                // materialized literal constant's address can never equal
                // a runtime string's), which is worse than an honest
                // compile error. Real content comparison needs a runtime
                // strcmp-style helper this pass doesn't add.
                Diag() << "frust: codegen error: string literal patterns in `match` are not supported yet\n";
                return false;
            }
            case PatternKind::Struct: {
                Diag() << "frust: codegen error: struct patterns in `match` are not supported yet\n";
                return false;
            }
            case PatternKind::Variant: {
                if (!enumTypeName) {
                    Diag() << "frust: codegen error: pattern '" << (pattern->pathSegments.empty() ? "" : pattern->pathSegments.back())
                               << "' expects an enum value, but this scrutinee's enum type is unknown\n";
                    return false;
                }
                if (pattern->pathSegments.empty()) {
                    Diag() << "frust: codegen internal error: variant pattern with no path\n";
                    return false;
                }
                const std::string& variantName = pattern->pathSegments.back();
                auto variantMapIt = enumVariantIndex.find(*enumTypeName);
                if (variantMapIt == enumVariantIndex.end() || !variantMapIt->second.count(variantName)) {
                    Diag() << "frust: codegen error: '" << *enumTypeName << "' has no variant '" << variantName << "'\n";
                    return false;
                }
                int tag = variantMapIt->second.at(variantName);
                llvm::Value* tagVal = builder.CreateLoad(llvm::Type::getInt64Ty(context), value);
                llvm::Value* tagMatch = builder.CreateICmpEQ(tagVal, builder.getInt64(tag));

                if (pattern->subPatterns.empty()) {
                    builder.CreateCondBr(tagMatch, onSuccess, onFailure);
                    return true;
                }

                llvm::StructType* payloadTy = enumVariantPayloadType[*enumTypeName][variantName];
                if (pattern->subPatterns.size() != payloadTy->getNumElements()) {
                    Diag() << "frust: codegen error: '" << *enumTypeName << "::" << variantName << "' takes "
                               << payloadTy->getNumElements() << " argument(s), pattern has "
                               << pattern->subPatterns.size() << "\n";
                    return false;
                }

                llvm::BasicBlock* payloadBB = llvm::BasicBlock::Create(context, "match.payload", currentFn);
                builder.CreateCondBr(tagMatch, payloadBB, onFailure);
                builder.SetInsertPoint(payloadBB);

                llvm::Value* payloadPtr = builder.CreateConstInBoundsGEP1_64(llvm::Type::getInt8Ty(context), value, 8);
                auto& fieldEnumTypes = enumVariantFieldEnumType[*enumTypeName][variantName];
                auto& fieldStructTypes = enumVariantFieldStructType[*enumTypeName][variantName];

                for (size_t i = 0; i < pattern->subPatterns.size(); ++i) {
                    llvm::Type* fieldLLVMTy = payloadTy->getElementType(static_cast<unsigned>(i));
                    llvm::Value* fieldPtr = builder.CreateStructGEP(payloadTy, payloadPtr, static_cast<unsigned>(i));
                    llvm::Value* fieldVal = builder.CreateLoad(fieldLLVMTy, fieldPtr);

                    bool isLastField = (i + 1 == pattern->subPatterns.size());
                    llvm::BasicBlock* fieldSuccessBB = isLastField ? onSuccess : llvm::BasicBlock::Create(context, "match.field", currentFn);
                    std::optional<std::string> fieldEnumName = (i < fieldEnumTypes.size()) ? fieldEnumTypes[i] : std::nullopt;
                    std::optional<std::string> fieldStructName = (i < fieldStructTypes.size()) ? fieldStructTypes[i] : std::nullopt;
                    if (!compilePatternTest(pattern->subPatterns[i], fieldVal, fieldEnumName, fieldSuccessBB, onFailure, currentFn, fieldStructName)) return false;
                    if (!isLastField) builder.SetInsertPoint(fieldSuccessBB);
                }
                return true;
            }
        }
        return false;
    }

    // `match scrutinee { pattern => expr ... }` - a generalized (N-way,
    // not just 2-way) version of compileIf's own then/else merge: each
    // arm's pattern is tested top-to-bottom via compilePatternTest, first
    // match wins, then the arm's body value feeds into a shared PHI merge
    // exactly like compileIf's thenV/elseV coercion above, just widened
    // from 2 incoming values to N.
    llvm::Value* compileMatch(const Expr& expr) {
        llvm::Value* scrutinee = compileExpr(expr.condExpr);
        if (!scrutinee) return nullptr;

        auto enumNameOpt = inferEnumTypeName(expr.condExpr);

        // Exhaustiveness (top-level only, per the plan - a nested
        // sub-pattern is not separately checked): every declared variant
        // covered, or a wildcard/binding catch-all arm present. A
        // non-enum scrutinee can never be proven exhaustive without a
        // catch-all, so one is always required there.
        bool hasCatchAll = false;
        std::set<std::string> coveredVariants;
        for (auto& arm : expr.matchArms) {
            if (arm.pattern->kind == PatternKind::Wildcard || arm.pattern->kind == PatternKind::Binding) {
                hasCatchAll = true;
            } else if (arm.pattern->kind == PatternKind::Variant && !arm.pattern->pathSegments.empty()) {
                coveredVariants.insert(arm.pattern->pathSegments.back());
            }
        }
        if (!hasCatchAll) {
            if (!enumNameOpt) {
                Diag() << "frust: codegen error: match is not exhaustive - add a `_` arm\n";
                return nullptr;
            }
            auto variantMapIt = enumVariantIndex.find(*enumNameOpt);
            if (variantMapIt != enumVariantIndex.end()) {
                for (auto& kv : variantMapIt->second) {
                    if (!coveredVariants.count(kv.first)) {
                        Diag() << "frust: codegen error: match is not exhaustive - missing variant '"
                                   << kv.first << "' of '" << *enumNameOpt << "' (add a `_` arm or cover every variant)\n";
                        return nullptr;
                    }
                }
            }
        }

        llvm::Function* theFunction = builder.GetInsertBlock()->getParent();
        llvm::BasicBlock* mergeBB = llvm::BasicBlock::Create(context, "match.end");
        std::vector<std::pair<llvm::Value*, llvm::BasicBlock*>> incoming;
        auto movedBefore = movedCollectionSlots;
        std::set<llvm::AllocaInst*> movedAfter;

        for (size_t i = 0; i < expr.matchArms.size(); ++i) {
            const MatchArm& arm = expr.matchArms[i];
            bool isLast = (i + 1 == expr.matchArms.size());

            llvm::BasicBlock* bodyBB = llvm::BasicBlock::Create(context, "match.arm", theFunction);
            llvm::BasicBlock* nextBB = isLast
                ? llvm::BasicBlock::Create(context, "match.no_match")
                : llvm::BasicBlock::Create(context, "match.next");

            // Per-arm scoping (mirrors item #10's Block fix) - this arm's
            // pattern bindings (both the value AND, since a bound payload
            // can now be struct/enum-typed - see enumVariantFieldStructType
            // - its static type) must not leak into the NEXT arm's test/
            // body, nor past the whole match.
            auto savedNamedValues = namedValues;
            auto savedNamedValueStructType = namedValueStructType;
            auto savedNamedValueEnumType = namedValueEnumType;

            if (!compilePatternTest(arm.pattern, scrutinee, enumNameOpt, bodyBB, nextBB, theFunction)) return nullptr;

            builder.SetInsertPoint(bodyBB);
            llvm::Value* armV = compileExpr(arm.body);
            if (!armV) return nullptr;
            bool armTerminated = blockTerminated;
            if (!armTerminated) movedAfter.insert(movedCollectionSlots.begin(), movedCollectionSlots.end());
            movedCollectionSlots = movedBefore;
            if (!armTerminated) builder.CreateBr(mergeBB);
            llvm::BasicBlock* armEndBB = builder.GetInsertBlock();
            blockTerminated = false;
            namedValues = savedNamedValues;
            namedValueStructType = savedNamedValueStructType;
            namedValueEnumType = savedNamedValueEnumType;
            if (!armTerminated) incoming.push_back({armV, armEndBB});

            theFunction->insert(theFunction->end(), nextBB);
            builder.SetInsertPoint(nextBB);

            if (isLast) {
                // Reached only if no arm's pattern matched at runtime -
                // per the exhaustiveness check above this should be
                // statically unreachable for an enum scrutinee with no
                // catch-all, but "should be" isn't "proven to the
                // compiler's own satisfaction" (no real semantic-analysis
                // pass exists - see this file's own header comment), so
                // fail loudly at runtime rather than fall through to
                // undefined behavior. Mirrors emitRefinementCheck's own
                // panic sequence exactly.
                llvm::FunctionCallee printFn = module.getOrInsertFunction("frust_print_str",
                    llvm::FunctionType::get(llvm::Type::getVoidTy(context), {llvm::PointerType::getUnqual(context)}, false));
                llvm::Constant* msgConst = llvm::ConstantDataArray::getString(context, "frust: no match arm matched at runtime\n");
                auto* msgGlobal = new llvm::GlobalVariable(module, msgConst->getType(), true, llvm::GlobalValue::PrivateLinkage, msgConst, ".match_panic_msg");
                builder.CreateCall(printFn, {msgGlobal});
                llvm::FunctionCallee exitFn = module.getOrInsertFunction("exit", llvm::FunctionType::get(llvm::Type::getVoidTy(context), {llvm::Type::getInt32Ty(context)}, false));
                builder.CreateCall(exitFn, {llvm::ConstantInt::get(llvm::Type::getInt32Ty(context), 1)});
                builder.CreateUnreachable();
            }
        }

        theFunction->insert(theFunction->end(), mergeBB);
        builder.SetInsertPoint(mergeBB);
        if (!incoming.empty()) movedCollectionSlots = movedAfter;

        if (incoming.empty()) {
            // Every arm terminated (e.g. every arm ends in `return`) -
            // mergeBB is unreachable, mirroring compileIf's own
            // both-branches-terminated case.
            builder.CreateUnreachable();
            blockTerminated = true;
            return llvm::ConstantInt::getTrue(context);
        }
        if (incoming.size() == 1) return incoming.front().first;

        bool allFirstClass = true;
        bool allSameType = true;
        llvm::Type* mergeType = incoming.front().first->getType();
        for (auto& inc : incoming) {
            if (!inc.first->getType()->isFirstClassType()) allFirstClass = false;
            if (inc.first->getType() != mergeType) allSameType = false;
        }
        if (!allFirstClass) return llvm::ConstantInt::getTrue(context); // dummy void-like value, mirrors compileIf

        if (!allSameType) {
            bool anyFloat = false;
            unsigned maxIntWidth = 0;
            for (auto& inc : incoming) {
                if (inc.first->getType()->isFloatingPointTy()) anyFloat = true;
                else if (inc.first->getType()->isIntegerTy() && inc.first->getType()->getIntegerBitWidth() > maxIntWidth) maxIntWidth = inc.first->getType()->getIntegerBitWidth();
            }
            mergeType = anyFloat ? llvm::Type::getDoubleTy(context) : llvm::Type::getIntNTy(context, maxIntWidth > 0 ? maxIntWidth : 64);
            for (auto& inc : incoming) inc.first = coerceToType(inc.first, mergeType);
        }

        llvm::PHINode* phi = builder.CreatePHI(mergeType, static_cast<unsigned>(incoming.size()), "matchtmp");
        std::vector<llvm::Value*> armValues;
        for (auto& inc : incoming) { phi->addIncoming(inc.first, inc.second); armValues.push_back(inc.first); }
        if (!mergeBranchTemps(phi, armValues)) return nullptr;
        return phi;
    }

    llvm::Value* compileWhile(const Expr& expr) {
        llvm::Function* theFunction = builder.GetInsertBlock()->getParent();

        llvm::BasicBlock* condBB = llvm::BasicBlock::Create(context, "whilecond", theFunction);
        llvm::BasicBlock* bodyBB = llvm::BasicBlock::Create(context, "whilebody");
        llvm::BasicBlock* mergeBB = llvm::BasicBlock::Create(context, "whilecont");

        builder.CreateBr(condBB);
        builder.SetInsertPoint(condBB);

        tempScopeStack.push_back({});
        llvm::Value* condV = compileExpr(expr.condExpr);
        if (!condV) { tempScopeStack.pop_back(); return nullptr; }

        // Convert condition to bool (i1)
        if (condV->getType()->isFloatingPointTy()) {
            condV = builder.CreateFCmpONE(condV, llvm::ConstantFP::get(context, llvm::APFloat(0.0)), "ifcond");
        } else if (condV->getType()->isIntegerTy() && condV->getType()->getIntegerBitWidth() != 1) {
            condV = builder.CreateICmpNE(condV, llvm::ConstantInt::get(condV->getType(), 0), "ifcond");
        }
        endConditionTemps();

        builder.CreateCondBr(condV, bodyBB, mergeBB);

        theFunction->insert(theFunction->end(), bodyBB);
        builder.SetInsertPoint(bodyBB);

        // continue re-checks the condition (condBB), break exits (mergeBB) -
        // same targets Loop/For use, just condBB doubles as While's own
        // "recheck" step instead of needing a dedicated increment block.
        loopStack.push_back({condBB, mergeBB});
        loopSharedScopeDepth.push_back(sharedScopeStack.size());
        loopOwnScopeDepth.push_back(ownScopeStack.size());
        enterLoopCollections();
        llvm::Value* bodyV = compileExpr(expr.lhs);
        leaveLoopCollections(!bodyV || blockTerminated);
        loopStack.pop_back();
        loopSharedScopeDepth.pop_back();
        loopOwnScopeDepth.pop_back();
        if (!bodyV) return nullptr;

        if (!blockTerminated) {
            builder.CreateBr(condBB);
        }
        blockTerminated = false; // Reset for merge block

        theFunction->insert(theFunction->end(), mergeBB);
        builder.SetInsertPoint(mergeBB);

        // While loops in Frust return void/dummy 0.
        return llvm::ConstantFP::get(context, llvm::APFloat(0.0));
    }

    // bodyBB always exists (has a br from the block before the loop and,
    // usually, a back-edge from its own tail) so it's never a dangling
    // reference; mergeBB can legitimately end up with zero predecessors if
    // the body never `break`s (no other construct feeds it, unlike While/
    // For's condBB->mergeBB edge) - that's dead/unreachable LLVM IR, not a
    // verifier failure, so don't "fix" it if you see it later.
    llvm::Value* compileLoop(const Expr& expr) {
        llvm::Function* theFunction = builder.GetInsertBlock()->getParent();

        llvm::BasicBlock* bodyBB = llvm::BasicBlock::Create(context, "loopbody", theFunction);
        llvm::BasicBlock* mergeBB = llvm::BasicBlock::Create(context, "loopcont");

        builder.CreateBr(bodyBB);
        builder.SetInsertPoint(bodyBB);

        loopStack.push_back({bodyBB, mergeBB});
        loopSharedScopeDepth.push_back(sharedScopeStack.size());
        loopOwnScopeDepth.push_back(ownScopeStack.size());
        enterLoopCollections();
        llvm::Value* bodyV = compileExpr(expr.lhs);
        leaveLoopCollections(!bodyV || blockTerminated);
        loopStack.pop_back();
        loopSharedScopeDepth.pop_back();
        loopOwnScopeDepth.pop_back();
        if (!bodyV) return nullptr;

        if (!blockTerminated) {
            builder.CreateBr(bodyBB);
        }
        blockTerminated = false;

        theFunction->insert(theFunction->end(), mergeBB);
        builder.SetInsertPoint(mergeBB);

        return llvm::ConstantFP::get(context, llvm::APFloat(0.0));
    }

    // Range-only iteration (`for i in a..b { }`, exclusive upper bound,
    // matching Rust convention) - no general iterator protocol, no
    // collection type exists yet either. `continue` targets a dedicated
    // increment block (incrBB), not condBB directly and not folded into
    // bodyBB's tail - that's what makes continue actually skip to
    // "increment then recheck" rather than re-running the body's start.
    llvm::Value* compileFor(const Expr& expr) {
        llvm::Function* theFunction = builder.GetInsertBlock()->getParent();

        llvm::Value* startV = compileExpr(expr.condExpr);
        llvm::Value* endV = compileExpr(expr.rhs);
        if (!startV || !endV) return nullptr;
        llvm::Type* counterTy = llvm::Type::getInt64Ty(context);
        startV = coerceToType(startV, counterTy);
        endV = coerceToType(endV, counterTy);

        llvm::IRBuilder<> tmpBuilder(&theFunction->getEntryBlock(), theFunction->getEntryBlock().begin());
        llvm::AllocaInst* counterAlloca = tmpBuilder.CreateAlloca(counterTy, nullptr, expr.text);
        builder.CreateStore(startV, counterAlloca);

        llvm::BasicBlock* condBB = llvm::BasicBlock::Create(context, "forcond", theFunction);
        llvm::BasicBlock* bodyBB = llvm::BasicBlock::Create(context, "forbody");
        llvm::BasicBlock* incrBB = llvm::BasicBlock::Create(context, "forincr");
        llvm::BasicBlock* mergeBB = llvm::BasicBlock::Create(context, "forcont");

        builder.CreateBr(condBB);
        builder.SetInsertPoint(condBB);
        llvm::Value* cur = builder.CreateLoad(counterTy, counterAlloca, expr.text);
        llvm::Value* cond = builder.CreateICmpSLT(cur, endV, "forcond");
        builder.CreateCondBr(cond, bodyBB, mergeBB);

        theFunction->insert(theFunction->end(), bodyBB);
        builder.SetInsertPoint(bodyBB);
        // Bound before compiling the body so the body can read the loop
        // var like any other identifier - re-loaded fresh each reference,
        // same as any other alloca-backed binding.
        namedValues[expr.text] = counterAlloca;

        loopStack.push_back({incrBB, mergeBB});
        loopSharedScopeDepth.push_back(sharedScopeStack.size());
        loopOwnScopeDepth.push_back(ownScopeStack.size());
        enterLoopCollections();
        llvm::Value* bodyV = compileExpr(expr.lhs);
        leaveLoopCollections(!bodyV || blockTerminated);
        loopStack.pop_back();
        loopSharedScopeDepth.pop_back();
        loopOwnScopeDepth.pop_back();
        if (!bodyV) return nullptr;

        if (!blockTerminated) {
            builder.CreateBr(incrBB);
        }
        blockTerminated = false;

        theFunction->insert(theFunction->end(), incrBB);
        builder.SetInsertPoint(incrBB);
        llvm::Value* cur2 = builder.CreateLoad(counterTy, counterAlloca, expr.text);
        llvm::Value* next = builder.CreateAdd(cur2, llvm::ConstantInt::get(counterTy, 1));
        builder.CreateStore(next, counterAlloca);
        builder.CreateBr(condBB);

        theFunction->insert(theFunction->end(), mergeBB);
        builder.SetInsertPoint(mergeBB);

        return llvm::ConstantFP::get(context, llvm::APFloat(0.0));
    }

    // Drops every shared local declared in a scope the loop body opened
    // (any sharedScopeStack frame at or past this loop's own recorded
    // entry depth) - break/continue bypass the frames' own natural
    // Block-exit drop entirely (blockTerminated short-circuits it), so
    // this is the only place those frames ever get cleaned up.
    void dropSharedScopesSinceLoopEntry() {
        size_t depth = loopSharedScopeDepth.back();
        for (size_t i = sharedScopeStack.size(); i-- > depth; ) {
            emitScopeDrops(sharedScopeStack[i], "");
        }
    }

    llvm::Value* compileBreak(const Expr& expr) {
        (void)expr;
        if (loopStack.empty()) {
            Diag() << "frust: codegen error: 'break' used outside of a loop\n";
            return nullptr;
        }
        dropSharedScopesSinceLoopEntry();
        dropOwnScopesSinceLoopEntry();
        dropCollectionsSinceLoopEntry();
        builder.CreateBr(loopStack.back().second);
        blockTerminated = true;
        return llvm::ConstantFP::get(context, llvm::APFloat(0.0));
    }

    llvm::Value* compileContinue(const Expr& expr) {
        (void)expr;
        if (loopStack.empty()) {
            Diag() << "frust: codegen error: 'continue' used outside of a loop\n";
            return nullptr;
        }
        dropSharedScopesSinceLoopEntry();
        dropOwnScopesSinceLoopEntry();
        dropCollectionsSinceLoopEntry();
        builder.CreateBr(loopStack.back().first);
        blockTerminated = true;
        return llvm::ConstantFP::get(context, llvm::APFloat(0.0));
    }

    // A tiny raw-heap-buffer helper, mirroring buffer.fr's own runtime-
    // helper pattern (8-byte slots, store/load whatever type actually
    // belongs there - opaque pointers carry no type info, so this needs
    // no bitcast) but implemented directly in codegen since this is
    // compiler-internal plumbing, not something Frust source calls.
    llvm::Value* mallocRaw(uint64_t sizeBytes) {
        llvm::FunctionCallee mallocFn = module.getOrInsertFunction("malloc",
            llvm::FunctionType::get(llvm::PointerType::getUnqual(context), {llvm::Type::getInt64Ty(context)}, false));
        return builder.CreateCall(mallocFn, {builder.getInt64(sizeBytes)});
    }
    llvm::Value* slotAddr(llvm::Value* basePtr, int index) {
        return builder.CreateConstInBoundsGEP1_64(llvm::Type::getInt8Ty(context), basePtr, index * 8);
    }

    // A `shared`-allocated block is one contiguous malloc: a 16-byte
    // { i64 strongCount, i64 weakCount } header immediately followed by
    // the payload struct (LANGUAGE_GAPS.md #7's weak-pointer work grew
    // this from a bare 8-byte strongCount, once `weak` needed a second
    // count alongside it) - the payload pointer (what every existing
    // struct code path actually holds and operates on) is always
    // exactly 16 bytes past the real (malloc'd) header pointer.
    llvm::Value* sharedHeaderPtr(llvm::Value* payloadPtr) {
        return builder.CreateConstInBoundsGEP1_64(llvm::Type::getInt8Ty(context), payloadPtr, -16);
    }
    llvm::Value* sharedWeakCountPtr(llvm::Value* headerPtr) {
        return builder.CreateConstInBoundsGEP1_64(llvm::Type::getInt8Ty(context), headerPtr, 8);
    }

    // Decrements `name`'s strong count. The PAYLOAD becomes unsafe to
    // read the moment strong hits zero (matches this project's existing
    // shared-drop contract exactly), but the HEADER BLOCK itself is only
    // actually free()'d once weakCount is ALSO zero - a `weak` reference
    // has to be able to read strongCount even after it hits zero (to
    // know upgrade() must correctly return None, not read freed memory).
    // If a weak reference was ever taken (weakCount > 0) and outlives
    // the last strong owner, the 16-byte header block is a real,
    // deliberate small leak - this pass has no automatic weak-drop
    // tracking (weakCount only ever increments, see compileWeakNew) - a
    // named, honest scope cut, not silently different from the "worst
    // case is always a leak" bar every other smart pointer in this file
    // is already held to. Emits real conditional control flow ("shared.
    // free"/"shared.cont" blocks) right at the current insert point,
    // then leaves the builder positioned in "shared.cont" so subsequent
    // code (another drop, or the actual return/branch instruction)
    // chains after it correctly.
    void dropSharedLocal(const std::string& name) {
        auto it = namedValues.find(name);
        if (it == namedValues.end()) return;
        llvm::Value* payloadPtr = it->second;
        llvm::Value* headerPtr = sharedHeaderPtr(payloadPtr);
        llvm::Type* i64Ty = llvm::Type::getInt64Ty(context);
        llvm::Value* strong = builder.CreateLoad(i64Ty, headerPtr, name + ".strong");
        llvm::Value* newStrong = builder.CreateSub(strong, builder.getInt64(1));
        builder.CreateStore(newStrong, headerPtr);
        llvm::Value* strongIsZero = builder.CreateICmpEQ(newStrong, builder.getInt64(0));
        // The last strong reference frees the struct's Array/Vector fields even if weak references keep the block
        // itself alive (they can no longer reach the fields: upgrade() fails once strongCount is 0).
        if (auto typeIt = namedValueStructType.find(name);
            typeIt != namedValueStructType.end() && structHasCollectionFields(typeIt->second)) {
            llvm::Function* fieldsFn = builder.GetInsertBlock()->getParent();
            llvm::BasicBlock* fieldsBB = llvm::BasicBlock::Create(context, "shared.fields", fieldsFn);
            llvm::BasicBlock* fieldsDoneBB = llvm::BasicBlock::Create(context, "shared.fields.done", fieldsFn);
            builder.CreateCondBr(strongIsZero, fieldsBB, fieldsDoneBB);
            builder.SetInsertPoint(fieldsBB);
            emitStructCollectionFieldFrees(payloadPtr, typeIt->second);
            builder.CreateBr(fieldsDoneBB);
            builder.SetInsertPoint(fieldsDoneBB);
        }
        llvm::Value* weakCountPtr = sharedWeakCountPtr(headerPtr);
        llvm::Value* weak = builder.CreateLoad(i64Ty, weakCountPtr, name + ".weak");
        llvm::Value* weakIsZero = builder.CreateICmpEQ(weak, builder.getInt64(0));
        llvm::Value* shouldFree = builder.CreateAnd(strongIsZero, weakIsZero);

        llvm::Function* theFunction = builder.GetInsertBlock()->getParent();
        llvm::BasicBlock* freeBB = llvm::BasicBlock::Create(context, "shared.free", theFunction);
        llvm::BasicBlock* contBB = llvm::BasicBlock::Create(context, "shared.cont", theFunction);
        builder.CreateCondBr(shouldFree, freeBB, contBB);

        builder.SetInsertPoint(freeBB);
        llvm::FunctionCallee freeFn = module.getOrInsertFunction("free",
            llvm::FunctionType::get(llvm::Type::getVoidTy(context), {llvm::PointerType::getUnqual(context)}, false));
        builder.CreateCall(freeFn, {headerPtr});
        builder.CreateBr(contBB);

        builder.SetInsertPoint(contBB);
    }

    // The retain counterpart to dropSharedLocal - increments `name`'s
    // strong count. Used only when an EXISTING shared value gets a
    // second (or later) strong owner via a plain rebinding
    // (`let b = a;`, `a` already shared) - a fresh `shared Foo{...}`
    // construction already starts its own header at strong=1 and never
    // calls this. Without this, `a` and `b` would each independently
    // decrement the SAME header at their own respective scope exits -
    // the second decrement reading (and then writing) already-freed
    // memory, a real use-after-free.
    void retainSharedLocal(const std::string& name) {
        auto it = namedValues.find(name);
        if (it == namedValues.end()) return;
        llvm::Value* headerPtr = sharedHeaderPtr(it->second);
        llvm::Value* strong = builder.CreateLoad(llvm::Type::getInt64Ty(context), headerPtr, name + ".strong");
        llvm::Value* newStrong = builder.CreateAdd(strong, builder.getInt64(1));
        builder.CreateStore(newStrong, headerPtr);
    }

    // Drops every shared-owning name in `names` (declaration order),
    // in reverse, except `skipName` - the name (if any) whose ownership
    // is propagating OUT of this scope as its value (a block's own tail
    // identifier, or an explicit `return name`) rather than ending here.
    void emitScopeDrops(const std::vector<std::string>& names, const std::string& skipName) {
        for (auto it = names.rbegin(); it != names.rend(); ++it) {
            if (*it == skipName) continue;
            if (namedValueSharedType.count(*it)) dropSharedLocal(*it);
        }
    }

    // `own T { ... }` automatic drop (LANGUAGE_GAPS.md #7's remaining
    // piece). Straight `free()`, no header, no refcount, no conditional
    // control flow - unlike dropSharedLocal, an `own` value is never
    // header-prefixed (payloadPtr IS the malloc'd pointer, see
    // compileHeapStructLiteral), so there's nothing to offset or check.
    void dropOwnLocal(const std::string& name) {
        auto it = namedValues.find(name);
        if (it == namedValues.end()) return;
        if (auto typeIt = namedValueStructType.find(name); typeIt != namedValueStructType.end())
            emitStructCollectionFieldFrees(it->second, typeIt->second);
        llvm::FunctionCallee freeFn = module.getOrInsertFunction("free",
            llvm::FunctionType::get(llvm::Type::getVoidTy(context), {llvm::PointerType::getUnqual(context)}, false));
        builder.CreateCall(freeFn, {it->second});
    }

    // Mirrors emitScopeDrops exactly, for ownScopeStack instead of
    // sharedScopeStack.
    void emitOwnScopeDrops(const std::vector<std::string>& names, const std::string& skipName) {
        for (auto it = names.rbegin(); it != names.rend(); ++it) {
            if (*it == skipName) continue;
            dropOwnLocal(*it);
        }
    }

    // Mirrors dropSharedScopesSinceLoopEntry exactly, for ownScopeStack.
    void dropOwnScopesSinceLoopEntry() {
        size_t depth = loopOwnScopeDepth.back();
        for (size_t i = ownScopeStack.size(); i-- > depth; ) {
            emitOwnScopeDrops(ownScopeStack[i], "");
        }
    }

    // Unconditional "does this subtree mention `name` as a bare
    // Identifier ANYWHERE" - deliberately position-blind (unlike
    // ownValueEscapes below), used only to decide whether `name` appears
    // AT ALL inside a nested control-flow construct, where this pass
    // doesn't attempt to reason about which branch/path actually runs.
    bool referencesIdentifier(const std::string& name, const Expr* node) {
        if (!node) return false;
        if (node->kind == ExprKind::Identifier && node->text == name) return true;
        if (referencesIdentifier(name, node->lhs)) return true;
        if (referencesIdentifier(name, node->rhs)) return true;
        if (referencesIdentifier(name, node->condExpr)) return true;
        if (referencesIdentifier(name, node->elseExpr)) return true;
        for (auto* s : node->statements) if (referencesIdentifier(name, s)) return true;
        for (auto* a : node->args) if (referencesIdentifier(name, a)) return true;
        for (auto& hc : node->handleCases) if (referencesIdentifier(name, hc.body)) return true;
        for (auto& arm : node->matchArms) if (referencesIdentifier(name, arm.body)) return true;
        return false;
    }

    // Recursively scans `node` (a statement in the SAME block an `own`-
    // bound name was just declared in, and everything after it) for a
    // use that this minimal pass can't safely reason about - LANGUAGE_GAPS.md
    // #7's remaining piece. Two real escape modes, checked directly:
    // passed as a Call argument, or used as the RHS-target of ANOTHER
    // `let` (a rebinding/aliasing use - `own` has no refcount to make a
    // second owner safe the way `shared`'s retain does). A THIRD,
    // broader check: ANY reference to `name` at all inside a nested
    // control-flow construct (if/while/loop/for/match/handle) is ALSO
    // treated as escaping, deliberately more conservative than strictly
    // necessary - a value propagating out through a nested block's own
    // tail (`if cond { x } else { other }`) needs cross-block reasoning
    // this minimal pass doesn't attempt, and getting that specific case
    // wrong would free a pointer still in active use. An explicit
    // `return name;`/the block's OWN direct tail identifier are
    // deliberately NOT checked here - those already have a real,
    // separate skip-at-that-exit-point mechanism (mirroring shared's own
    // skipName, wired into the Block/Return cases below), so tracking
    // still safely applies to them. Field/method-call-receiver reads are
    // NOT escapes either (a read through the pointer, not a hand-off) -
    // deliberately not flagged, or this feature would never track
    // anything (`self.value`-style access is a Member whose own lhs is
    // an Identifier, indistinguishable from an escape without this
    // narrower, position-aware check).
    bool ownValueEscapes(const std::string& name, const Expr* node) {
        if (!node) return false;

        if ((node->kind == ExprKind::If || node->kind == ExprKind::While
             || node->kind == ExprKind::Loop || node->kind == ExprKind::For
             || node->kind == ExprKind::Match || node->kind == ExprKind::Handle)
            && referencesIdentifier(name, node)) {
            return true;
        }

        for (auto* a : node->args) {
            if (a->kind == ExprKind::Identifier && a->text == name) return true;
        }
        if (node->kind == ExprKind::Let && node->lhs
            && node->lhs->kind == ExprKind::Identifier && node->lhs->text == name) {
            return true;
        }

        if (ownValueEscapes(name, node->lhs)) return true;
        if (ownValueEscapes(name, node->rhs)) return true;
        if (ownValueEscapes(name, node->condExpr)) return true;
        if (ownValueEscapes(name, node->elseExpr)) return true;
        for (auto* s : node->statements) if (ownValueEscapes(name, s)) return true;
        for (auto* a : node->args) if (ownValueEscapes(name, a)) return true;
        for (auto& hc : node->handleCases) if (ownValueEscapes(name, hc.body)) return true;
        for (auto& arm : node->matchArms) if (ownValueEscapes(name, arm.body)) return true;
        return false;
    }

    llvm::Value* compilePerform(const Expr& expr) {
        if (!currentCoroHandle) {
            Diag() << "frust: perform used outside of a coroutine function\n";
            return nullptr;
        }

        // Real declared param types come from the matching `effect`
        // declaration - without this, every performed argument was
        // silently forced through a single f64 slot (a String argument,
        // e.g. the spec's own `effect Log(msg: String)`, would corrupt
        // the pointer through a double reinterpretation), and only
        // args[0] was ever sent at all - extra arguments were silently
        // dropped, no error.
        auto declIt = effectDecls.find(expr.text);
        if (declIt == effectDecls.end()) {
            Diag() << "frust: codegen error: unknown effect '" << expr.text << "' - no matching 'effect' declaration\n";
            return nullptr;
        }
        EffectDecl* decl = declIt->second;
        if (expr.args.size() != decl->params.size()) {
            Diag() << "frust: codegen error: effect '" << expr.text << "' expects " << decl->params.size()
                       << " argument(s), got " << expr.args.size() << "\n";
            return nullptr;
        }

        int effectId = std::hash<std::string>{}(expr.text) & 0x7FFFFFFF;
        llvm::Value* effectIdVal = builder.getInt32(effectId);

        llvm::Value* argBufPtr;
        if (expr.args.empty()) {
            argBufPtr = llvm::ConstantPointerNull::get(llvm::PointerType::getUnqual(context));
        } else {
            argBufPtr = mallocRaw(8 * expr.args.size());
            for (size_t i = 0; i < expr.args.size(); ++i) {
                llvm::Value* argVal = compileExpr(expr.args[i]);
                if (!argVal) return nullptr;
                llvm::Type* declaredTy = resolveType(decl->params[i].type);
                argVal = coerceToType(argVal, declaredTy);
                builder.CreateStore(argVal, slotAddr(argBufPtr, static_cast<int>(i)));
            }
        }

        llvm::Value* idPtr = builder.CreateStructGEP(getPromiseType(), currentPromiseAlloc, 0);
        builder.CreateStore(effectIdVal, idPtr);

        llvm::Value* argPtr = builder.CreateStructGEP(getPromiseType(), currentPromiseAlloc, 1);
        builder.CreateStore(argBufPtr, argPtr);

        llvm::Function* coroSaveFn = llvm::Intrinsic::getDeclaration(&module, llvm::Intrinsic::coro_save);
        llvm::Function* coroSuspendFn = llvm::Intrinsic::getDeclaration(&module, llvm::Intrinsic::coro_suspend);
        
        llvm::Value* saveToken = builder.CreateCall(coroSaveFn, {currentCoroHandle});
        llvm::Value* suspendResult = builder.CreateCall(coroSuspendFn, {saveToken, builder.getInt1(false)});
        
        llvm::Function* llvmFn = builder.GetInsertBlock()->getParent();
        llvm::BasicBlock* resumeBB = llvm::BasicBlock::Create(context, "resume", llvmFn);
        
        llvm::SwitchInst* sw = builder.CreateSwitch(suspendResult, currentSuspendBB, 2);
        sw->addCase(builder.getInt8(0), resumeBB);
        sw->addCase(builder.getInt8(1), currentCleanupBB);
        
        builder.SetInsertPoint(resumeBB);
        
        llvm::Value* resumePtr = builder.CreateStructGEP(getPromiseType(), currentPromiseAlloc, 2);
        return builder.CreateLoad(llvm::Type::getDoubleTy(context), resumePtr, "resumeVal");
    }

    llvm::Value* compileHandle(const Expr& expr) {
        llvm::Value* coroHandle = compileExpr(expr.lhs);
        if (!coroHandle) return nullptr;
        
        llvm::Function* llvmFn = builder.GetInsertBlock()->getParent();
        
        llvm::BasicBlock* loopBB = llvm::BasicBlock::Create(context, "handle_loop", llvmFn);
        llvm::BasicBlock* doneBB = llvm::BasicBlock::Create(context, "handle_done", llvmFn);
        llvm::BasicBlock* dispatchBB = llvm::BasicBlock::Create(context, "handle_dispatch", llvmFn);
        
        builder.CreateBr(loopBB);
        builder.SetInsertPoint(loopBB);
        
        llvm::Function* coroDoneFn = llvm::Intrinsic::getDeclaration(&module, llvm::Intrinsic::coro_done);
        llvm::Value* isDone = builder.CreateCall(coroDoneFn, {coroHandle});
        builder.CreateCondBr(isDone, doneBB, dispatchBB);
        
        builder.SetInsertPoint(dispatchBB);
        
        llvm::Function* coroPromiseFn = llvm::Intrinsic::getDeclaration(&module, llvm::Intrinsic::coro_promise);
        llvm::Value* promiseI8 = builder.CreateCall(coroPromiseFn, {
            coroHandle, 
            builder.getInt32(8),
            builder.getInt1(false)
        });
        llvm::Value* promisePtr = builder.CreateBitCast(promiseI8, llvm::PointerType::getUnqual(getPromiseType()));
        
        llvm::Value* idPtr = builder.CreateStructGEP(getPromiseType(), promisePtr, 0);
        llvm::Value* effectIdVal = builder.CreateLoad(llvm::Type::getInt32Ty(context), idPtr);
        
        llvm::SwitchInst* sw = builder.CreateSwitch(effectIdVal, loopBB, expr.handleCases.size());
        
        for (const auto& hc : expr.handleCases) {
            llvm::BasicBlock* caseBB = llvm::BasicBlock::Create(context, "handle_case_" + hc.effectName, llvmFn);
            int eId = std::hash<std::string>{}(hc.effectName) & 0x7FFFFFFF;
            sw->addCase(builder.getInt32(eId), caseBB);
            
            builder.SetInsertPoint(caseBB);

            // Bind EVERY handler param (not just params[0] - the original
            // code silently dropped any effect argument past the first),
            // each to its own real declared type from the matching
            // `effect` decl, unpacked from compilePerform's arg buffer.
            // Also actually restores whatever the name was bound to
            // before, or removes the binding entirely if it wasn't bound
            // at all - the original code saved oldParam but never
            // restored it, so a handler param that shadowed an outer
            // local permanently corrupted that local for the rest of the
            // function.
            auto declIt = effectDecls.find(hc.effectName);
            EffectDecl* decl = (declIt != effectDecls.end()) ? declIt->second : nullptr;

            std::vector<std::pair<std::string, llvm::Value*>> savedParams;
            llvm::Value* argBufPtrLoaded = nullptr;
            if (!hc.params.empty() && decl && !decl->params.empty()) {
                llvm::Value* argPtrSlot = builder.CreateStructGEP(getPromiseType(), promisePtr, 1);
                argBufPtrLoaded = builder.CreateLoad(llvm::PointerType::getUnqual(context), argPtrSlot);
            }
            for (size_t i = 0; i < hc.params.size(); ++i) {
                const std::string& pName = hc.params[i].name;
                savedParams.push_back({ pName, namedValues.count(pName) ? namedValues[pName] : nullptr });

                if (decl && i < decl->params.size() && argBufPtrLoaded) {
                    llvm::Type* declaredTy = resolveType(decl->params[i].type);
                    llvm::Value* argVal = builder.CreateLoad(declaredTy, slotAddr(argBufPtrLoaded, static_cast<int>(i)));
                    namedValues[pName] = argVal;
                }
            }

            llvm::Value* oldHandleForResume = currentActiveHandleForResume;
            llvm::Value* oldPromiseForResume = currentActivePromiseForResume;
            currentActiveHandleForResume = coroHandle;
            currentActivePromiseForResume = promisePtr;

            compileExpr(hc.body);

            currentActiveHandleForResume = oldHandleForResume;
            currentActivePromiseForResume = oldPromiseForResume;

            for (auto& saved : savedParams) {
                if (saved.second) namedValues[saved.first] = saved.second;
                else namedValues.erase(saved.first);
            }

            if (!blockTerminated) {
                // After executing the handler (which should include a resume()), loop back to check if it yielded another effect or finished.
                builder.CreateBr(loopBB);
            }
        }
        
        builder.SetInsertPoint(doneBB);
        
        llvm::Function* coroPromiseFn2 = llvm::Intrinsic::getDeclaration(&module, llvm::Intrinsic::coro_promise);
        llvm::Value* promiseI8_2 = builder.CreateCall(coroPromiseFn2, {coroHandle, builder.getInt32(8), builder.getInt1(false)});
        llvm::Value* promisePtr2 = builder.CreateBitCast(promiseI8_2, llvm::PointerType::getUnqual(getPromiseType()));
        
        llvm::Value* retPtr = builder.CreateStructGEP(getPromiseType(), promisePtr2, 3);
        llvm::Value* finalRetVal = builder.CreateLoad(llvm::Type::getDoubleTy(context), retPtr);
        
        llvm::Function* coroDestroyFn = llvm::Intrinsic::getDeclaration(&module, llvm::Intrinsic::coro_destroy);
        builder.CreateCall(coroDestroyFn, {coroHandle});
        
        return finalRetVal;
    }

    llvm::Value* compileResume(const Expr& expr) {
        if (!currentActiveHandleForResume) {
            Diag() << "frust: resume used outside of a handler\n";
            return nullptr;
        }
        
        llvm::Value* resumeVal = llvm::ConstantFP::get(context, llvm::APFloat(0.0));
        if (expr.lhs) {
            llvm::Value* rv = compileExpr(expr.lhs);
            if (rv) resumeVal = coerceToType(rv, llvm::Type::getDoubleTy(context));
        }
        
        llvm::Value* resumePtr = builder.CreateStructGEP(getPromiseType(), currentActivePromiseForResume, 2);
        builder.CreateStore(resumeVal, resumePtr);
        
        llvm::Function* coroResumeFn = llvm::Intrinsic::getDeclaration(&module, llvm::Intrinsic::coro_resume);
        builder.CreateCall(coroResumeFn, {currentActiveHandleForResume});
        
        return llvm::ConstantFP::get(context, llvm::APFloat(0.0));
    }

    // "TypeName::methodName" - matches the same "::"-joining convention
    // compileCall's Path handling already produces for lookups, so calling
    // a method's LLVM function symbol works via the exact same string
    // format as any other qualified call.
    static std::string mangleMethodName(const std::string& typeName, const std::string& methodName) {
        return typeName + "::" + methodName;
    }

    // Pass-3 step: for one `impl InterfaceName for TypeName { ... }` block
    // (its methods already compiled to real llvm::Functions by Pass 2),
    // emit a constant array of function pointers, one slot per interface
    // method in DECLARATION order, each pointing at this type's compiled
    // implementation. This is the actual vtable a fat-pointer interface
    // value's second word points at.
    bool buildVtable(const ImplDecl& impl) {
        auto ifaceIt = interfaceDecls.find(impl.interfaceName);
        if (ifaceIt == interfaceDecls.end()) {
            Diag() << "frust: codegen error: '" << impl.typeName << "' implements unknown interface '" << impl.interfaceName << "'\n";
            return false;
        }
        InterfaceDecl* iface = ifaceIt->second;

        std::vector<llvm::Constant*> slots;
        slots.reserve(iface->methods.size());
        for (auto& sig : iface->methods) {
            std::string mangled = mangleMethodName(impl.typeName, sig.name);
            llvm::Function* fn = module.getFunction(mangled);
            if (!fn) {
                Diag() << "frust: codegen error: '" << impl.typeName << "' does not implement '"
                           << impl.interfaceName << "::" << sig.name << "' (required by the interface)\n";
                return false;
            }
            slots.push_back(fn);
        }

        llvm::ArrayType* vtableTy = llvm::ArrayType::get(llvm::PointerType::getUnqual(context), slots.size());
        llvm::Constant* init = llvm::ConstantArray::get(vtableTy, slots);
        std::string vtableName = "." + impl.interfaceName + "$" + impl.typeName + ".vtable";
        auto* global = new llvm::GlobalVariable(module, vtableTy, true, llvm::GlobalValue::PrivateLinkage, init, vtableName);
        vtables[mangleMethodName(impl.interfaceName, impl.typeName)] = global;
        return true;
    }

    // Wraps a concrete struct pointer (already known to be `concreteTypeName`)
    // as a fat pointer satisfying `interfaceName`, using the vtable
    // buildVtable already built for that exact pair. Returns nullptr (with
    // a message already printed) if no such `impl Interface for Type` block
    // exists - "used a struct where an interface was expected" without ever
    // implementing it is a real error, not a silent gap.
    llvm::Value* wrapAsInterface(llvm::Value* concretePtr, const std::string& interfaceName, const std::string& concreteTypeName) {
        auto it = vtables.find(mangleMethodName(interfaceName, concreteTypeName));
        if (it == vtables.end()) {
            Diag() << "frust: codegen error: '" << concreteTypeName << "' does not implement interface '" << interfaceName << "'\n";
            return nullptr;
        }
        llvm::Value* fat = llvm::UndefValue::get(fatPointerType());
        fat = builder.CreateInsertValue(fat, concretePtr, {0});
        fat = builder.CreateInsertValue(fat, it->second, {1});
        return fat;
    }

    // Recursively finds every explicit-generic-arg call site
    // (`identity::<i64>(x)`) in a function/method body, for
    // compileProgram's Pass 1.5 pre-monomorphization sweep. Same
    // recursive-walk shape as hasPerform/collectFreeVariables. Only
    // records a site when the callee actually names a KNOWN generic
    // function template - an explicit-generic-arg call to something
    // that isn't one is left alone here (compileCall will report its
    // own real error when it actually tries to compile that call).
    void collectGenericCallSites(const Expr* node, std::vector<std::pair<std::string, std::vector<std::string>>>& sites) {
        if (!node) return;
        if (node->kind == ExprKind::Call && node->lhs && !node->lhs->explicitGenericArgs.empty()) {
            std::string targetName;
            if (node->lhs->kind == ExprKind::Identifier) {
                targetName = node->lhs->text;
            } else if (node->lhs->kind == ExprKind::Path) {
                targetName = node->lhs->pathSegments.front();
                for (size_t i = 1; i < node->lhs->pathSegments.size(); ++i) targetName += "::" + node->lhs->pathSegments[i];
            }
            if (!targetName.empty() && genericFunctionTemplates.count(targetName)) {
                std::vector<std::string> concreteArgNames;
                bool allTypeArgs = true;
                for (auto& arg : node->lhs->explicitGenericArgs) {
                    if (arg.isIntConst || !arg.type) { allTypeArgs = false; break; }
                    concreteArgNames.push_back(arg.type->name);
                }
                if (allTypeArgs) sites.push_back({targetName, concreteArgNames});
            }
        }
        collectGenericCallSites(node->lhs, sites);
        collectGenericCallSites(node->rhs, sites);
        collectGenericCallSites(node->condExpr, sites);
        collectGenericCallSites(node->elseExpr, sites);
        for (auto* s : node->statements) collectGenericCallSites(s, sites);
        for (auto* a : node->args) collectGenericCallSites(a, sites);
        for (auto& hc : node->handleCases) collectGenericCallSites(hc.body, sites);
        for (auto& arm : node->matchArms) collectGenericCallSites(arm.body, sites);
    }

    // Recursively collects free-variable references in a closure body -
    // an Identifier that names something already bound in the ENCLOSING
    // scope (namedValues, as of the closure literal's own construction
    // site) but isn't one of the closure's own parameters. Same
    // recursive-walk shape as hasPerform (lhs/rhs/condExpr/elseExpr/
    // statements/args/handleCases) but has to be a member (not a free
    // function like hasPerform) since it needs namedValues/
    // module.getFunction() to tell "capture the outer variable" apart
    // from "a known top-level function name" and "purely local to the
    // closure body" - a name only ever bound INSIDE the closure (e.g. a
    // nested `let`) is never in the OUTER namedValues at this point, so
    // it's excluded for free, no separate "bound names grows as we
    // descend" tracking needed. Named limitation: no shadowing
    // awareness - a closure-body `let` that reuses an outer variable's
    // name is misidentified as referencing the outer capture. Avoid
    // reusing a captured name for a closure-local, same as every other
    // real, bounded v1 cut in this file.
    void collectFreeVariables(const Expr* node, const std::set<std::string>& boundNames,
                               std::set<std::string>& seen, std::vector<std::string>& order) {
        if (!node) return;
        if (node->kind == ExprKind::Identifier) {
            const std::string& name = node->text;
            if (!boundNames.count(name) && namedValues.count(name) && !seen.count(name) && !module.getFunction(name)) {
                seen.insert(name);
                order.push_back(name);
            }
            return;
        }
        collectFreeVariables(node->lhs, boundNames, seen, order);
        collectFreeVariables(node->rhs, boundNames, seen, order);
        collectFreeVariables(node->condExpr, boundNames, seen, order);
        collectFreeVariables(node->elseExpr, boundNames, seen, order);
        for (auto* s : node->statements) collectFreeVariables(s, boundNames, seen, order);
        for (auto* a : node->args) collectFreeVariables(a, boundNames, seen, order);
        for (auto& hc : node->handleCases) collectFreeVariables(hc.body, boundNames, seen, order);
    }

    // `|params| -> RetType { body }` (LANGUAGE_GAPS.md #6). Represented
    // as the exact same fat pointer wrapAsInterface builds for interface
    // dispatch - { ptr code, ptr env } - reused deliberately, not a
    // second mechanism. Capture is BY VALUE ONLY, copied into a real,
    // heap-allocated (malloc'd) env struct at the closure literal's own
    // construction site - a real, named v1 limitation: by-reference
    // capture would need lifetime/escape analysis this project doesn't
    // have. `perform` inside a closure body is rejected outright - no
    // coroutine-trampoline machinery exists for a closure's own
    // generated function.
    llvm::Value* compileClosureLiteral(const Expr& expr) {
        if (hasPerform(expr.lhs)) {
            Diag() << "frust: codegen error: 'perform' inside a closure body isn't supported yet\n";
            return nullptr;
        }

        std::set<std::string> paramNames;
        for (auto& p : expr.params) paramNames.insert(p.name);
        std::set<std::string> seen;
        std::vector<std::string> captured;
        collectFreeVariables(expr.lhs, paramNames, seen, captured);
        // A closure can outlive the scope it was made in, so it can't hold a borrow of an Array or Vector, and it
        // can't own one either (nothing frees a closure's environment) - FrustLang#47.
        for (auto& name : captured) {
            if (ownedCollections.count(name) || borrowedCollections.count(name)) {
                Diag() << "frust: codegen error: a closure can't capture the Array or Vector '" << name
                       << "' - pass it to the closure as a parameter instead\n";
                hadCodegenError = true;
                return nullptr;
            }
        }

        std::vector<llvm::Type*> capturedTypes;
        for (auto& name : captured) capturedTypes.push_back(namedValues[name]->getType());
        llvm::StructType* envTy = llvm::StructType::get(context, capturedTypes);

        uint64_t envSize = module.getDataLayout().getTypeAllocSize(envTy);
        llvm::Value* envPtr = builder.CreateCall(getMallocFn(),
            {llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), envSize)});
        for (size_t i = 0; i < captured.size(); ++i) {
            llvm::Value* fieldPtr = builder.CreateStructGEP(envTy, envPtr, (unsigned)i);
            builder.CreateStore(namedValues[captured[i]], fieldPtr);
        }

        std::vector<llvm::Type*> paramTypes;
        for (auto& p : expr.params) paramTypes.push_back(resolveType(p.type));
        llvm::Type* retType = expr.typeAnnotation ? resolveType(expr.typeAnnotation) : llvm::Type::getVoidTy(context);

        std::vector<llvm::Type*> trampolineParamTypes;
        trampolineParamTypes.push_back(llvm::PointerType::getUnqual(context)); // env
        for (auto* t : paramTypes) trampolineParamTypes.push_back(t);
        llvm::FunctionType* trampolineTy = llvm::FunctionType::get(retType, trampolineParamTypes, false);
        std::string trampolineName = "closure$" + std::to_string(closureCounter++);
        llvm::Function* trampolineFn = llvm::Function::Create(trampolineTy, llvm::Function::InternalLinkage, trampolineName, module);

        // Save the enclosing (currently-being-compiled) function's whole
        // scope - compiling the trampoline body repoints the builder and
        // every namedValue* map at a fresh function entirely, and none
        // of that may leak back once this closure literal is done.
        auto savedIP = builder.saveIP();
        auto savedNamedValues = namedValues;
        auto savedStructType = namedValueStructType;
        auto savedRawPointee = namedValueRawPointeeType;
        auto savedVectorElem = namedValueVectorElementType;
        auto savedArraySize = namedValueArraySize;
        auto savedArrayElem = namedValueArrayElementType;
        auto savedInterfaceType = namedValueInterfaceType;
        auto savedClosureSig = namedValueClosureSignature;
        auto savedSharedType = namedValueSharedType;
        auto savedEnumType = namedValueEnumType;
        auto savedWeakType = namedValueWeakType;
        auto savedSharedScopeStack = sharedScopeStack;
        auto savedLoopSharedScopeDepth = loopSharedScopeDepth;
        auto savedOwnScopeStack = ownScopeStack;
        auto savedLoopOwnScopeDepth = loopOwnScopeDepth;
        llvm::Type* savedRetType = currentFnRetType;
        bool savedBlockTerminated = blockTerminated;

        auto restoreState = [&]() {
            builder.restoreIP(savedIP);
            namedValues = savedNamedValues;
            namedValueStructType = savedStructType;
            namedValueRawPointeeType = savedRawPointee;
            namedValueVectorElementType = savedVectorElem;
            namedValueArraySize = savedArraySize;
            namedValueArrayElementType = savedArrayElem;
            namedValueInterfaceType = savedInterfaceType;
            namedValueClosureSignature = savedClosureSig;
            namedValueSharedType = savedSharedType;
            namedValueEnumType = savedEnumType;
            namedValueWeakType = savedWeakType;
            sharedScopeStack = savedSharedScopeStack;
            loopSharedScopeDepth = savedLoopSharedScopeDepth;
            ownScopeStack = savedOwnScopeStack;
            loopOwnScopeDepth = savedLoopOwnScopeDepth;
            currentFnRetType = savedRetType;
            blockTerminated = savedBlockTerminated;
        };

        namedValues.clear();
        namedValueStructType.clear();
        namedValueRawPointeeType.clear();
        namedValueVectorElementType.clear();
        namedValueArraySize.clear();
        namedValueArrayElementType.clear();
        namedValueInterfaceType.clear();
        namedValueClosureSignature.clear();
        namedValueSharedType.clear();
        namedValueEnumType.clear();
        namedValueWeakType.clear();
        sharedScopeStack.clear();
        loopSharedScopeDepth.clear();
        ownScopeStack.clear();
        loopOwnScopeDepth.clear();
        CollectionStateScope collectionState(*this);
        if (!beginCollectionFunction(expr.typeAnnotation, expr.params)) {
            restoreState();
            trampolineFn->eraseFromParent();
            return nullptr;
        }

        llvm::BasicBlock* bb = llvm::BasicBlock::Create(context, "entry", trampolineFn);
        builder.SetInsertPoint(bb);
        blockTerminated = false;
        currentFnRetType = retType;

        auto argIt = trampolineFn->args().begin();
        llvm::Value* envArg = &*argIt;
        envArg->setName("env");
        ++argIt;

        for (size_t i = 0; i < captured.size(); ++i) {
            const std::string& name = captured[i];
            llvm::Value* fieldPtr = builder.CreateStructGEP(envTy, envArg, (unsigned)i);
            namedValues[name] = builder.CreateLoad(capturedTypes[i], fieldPtr, name);
            if (savedStructType.count(name)) namedValueStructType[name] = savedStructType[name];
            if (savedRawPointee.count(name)) namedValueRawPointeeType[name] = savedRawPointee[name];
            if (savedVectorElem.count(name)) namedValueVectorElementType[name] = savedVectorElem[name];
            if (savedArraySize.count(name)) namedValueArraySize[name] = savedArraySize[name];
            if (savedArrayElem.count(name)) namedValueArrayElementType[name] = savedArrayElem[name];
            if (savedInterfaceType.count(name)) namedValueInterfaceType[name] = savedInterfaceType[name];
            if (savedClosureSig.count(name)) namedValueClosureSignature[name] = savedClosureSig[name];
            if (savedEnumType.count(name)) namedValueEnumType[name] = savedEnumType[name];
            if (savedWeakType.count(name)) namedValueWeakType[name] = savedWeakType[name];
        }

        for (auto& p : expr.params) {
            argIt->setName(p.name);
            namedValues[p.name] = &*argIt;
            if (auto structName = resolveStructTypeName(p.type)) namedValueStructType[p.name] = *structName;
            if (auto ifaceName = resolveInterfaceName(p.type)) namedValueInterfaceType[p.name] = *ifaceName;
            if (p.type && p.type->isRawPointer) namedValueRawPointeeType[p.name] = p.type->name;
            if (p.type && p.type->name == "Array" && !recordArrayBinding(p.name, p.type)) {
                restoreState();
                trampolineFn->eraseFromParent();
                return nullptr;
            }
            ++argIt;
        }

        llvm::Value* result = compileExpr(expr.lhs);
        if (!blockTerminated && result && !endCollectionFunction(result)) result = nullptr;
        if (!blockTerminated) {
            if (retType->isVoidTy()) {
                builder.CreateRetVoid();
            } else if (result) {
                builder.CreateRet(coerceToType(result, retType));
            } else {
                Diag() << "frust: codegen error: closure body has no return value\n";
                restoreState();
                trampolineFn->eraseFromParent();
                return nullptr;
            }
        }

        std::string errMsg;
        llvm::raw_string_ostream os(errMsg);
        bool verifyFailed = llvm::verifyFunction(*trampolineFn, &os);

        restoreState();

        if (verifyFailed) {
            Diag() << "frust: LLVM verification failed for closure: " << os.str() << "\n";
            trampolineFn->eraseFromParent();
            return nullptr;
        }

        llvm::Value* fat = llvm::UndefValue::get(fatPointerType());
        fat = builder.CreateInsertValue(fat, trampolineFn, {0});
        fat = builder.CreateInsertValue(fat, envPtr, {1});
        return fat;
    }

    // Call-site argument coercion, interface-aware. Was: every call site
    // just did coerceToType(v, argTypeIt->getType()), which only ever sees
    // the resolved llvm::Type* - fine for numeric widening, but every
    // interface resolves to the exact same generic { ptr, ptr } shape, so
    // there's no way to recover "which interface" from the LLVM type
    // alone. This looks at the parameter's real declared TypeExpr instead:
    // if it names an interface and the argument is still a plain concrete
    // value (not already wrapped), wrap it via wrapAsInterface using the
    // argument EXPRESSION's own inferred struct type - the same
    // AST-level lookup namedValueStructType/inferStructTypeName already
    // provide for the `let x: Interface = ...` case, now reused at call
    // sites too. Anything else falls through to the existing numeric/
    // pointer coercion unchanged.
    llvm::Value* coerceArgForParam(llvm::Value* argVal, const Expr* argExpr, const TypeExpr* paramType) {
        if (auto ifaceName = resolveInterfaceName(paramType)) {
            if (argVal->getType() == fatPointerType()) return argVal; // already a fat pointer - trust it as-is
            auto concreteTypeName = inferStructTypeName(argExpr);
            if (!concreteTypeName) {
                Diag() << "frust: codegen error: argument for interface-typed parameter '" << *ifaceName
                           << "' needs a struct-valued expression\n";
                return nullptr;
            }
            return wrapAsInterface(argVal, *ifaceName, *concreteTypeName);
        }
        return coerceToType(argVal, resolveType(paramType));
    }

public:
    // Pass-1 step: create the llvm::Function (signature only, no body) so
    // module.getFunction() lookups succeed for any call regardless of
    // textual declaration order - see compileProgram's two-pass comment.
    llvm::Function* declareFunctionSignature(const FunctionDecl& fn) {
        std::string llvmName = fn.isMethod ? mangleMethodName(fn.selfTypeName, fn.name) : fn.name;
        bool isCoro = hasPerform(fn.body);

        std::vector<llvm::Type*> paramTypes;
        if (fn.isMethod) paramTypes.push_back(llvm::PointerType::getUnqual(context)); // self, always by pointer in v1
        for (auto& p : fn.params) paramTypes.push_back(resolveType(p.type));

        llvm::Type* declaredRetType = fn.returnType ? resolveType(fn.returnType) : llvm::Type::getVoidTy(context);
        llvm::Type* retType = isCoro ? llvm::PointerType::getUnqual(context) : declaredRetType;

        if (fn.isExtern) {
            CollectionType hostReturn;
            if (collectionTypeOf(fn.returnType, hostReturn) != 0) {
                Diag() << "frust: codegen error: host function '" << fn.name << "' can't return an Array or Vector - "
                       << "FRust only owns collections it creates; have the host fill one passed in instead\n";
                hadCodegenError = true;
            }
        }
        llvm::FunctionType* ft = llvm::FunctionType::get(retType, paramTypes, false);
        llvm::Function* llvmFn = llvm::Function::Create(ft, llvm::Function::ExternalLinkage, llvmName, module);
                // Was unconditional - marked every function as a presplit
        // coroutine to LLVM's coroutine-splitting pass regardless of
        // whether it actually contains a `perform` (isCoro, computed
        // above). An ordinary function that never suspends has no
        // business being run through coroutine lowering.
        if (isCoro) llvmFn->setPresplitCoroutine();

        if (fn.isMethod) methods[llvmName] = &fn;
        functionDeclsByName[llvmName] = &fn;
        return llvmFn;
    }

    // Pass-2 step: fill in the body for a signature declareFunctionSignature
    // already created.
    llvm::Function* compileFunction(const FunctionDecl& fn) {
        std::string llvmName = fn.isMethod ? mangleMethodName(fn.selfTypeName, fn.name) : fn.name;
        llvm::Function* llvmFn = module.getFunction(llvmName);
        if (!llvmFn) {
            Diag() << "frust: codegen internal error: '" << llvmName << "' has no declared signature\n";
            return nullptr;
        }

        bool isCoro = hasPerform(fn.body);
        llvm::Type* declaredRetType = fn.returnType ? resolveType(fn.returnType) : llvm::Type::getVoidTy(context);

        if (fn.isExtern) {
            return llvmFn;
        }

        llvm::Type* prevFnRetType = currentFnRetType;
        currentFnRetType = declaredRetType;

        namedValues.clear();
        namedValueStructType.clear();
        namedValueRawPointeeType.clear();
        namedValueVectorElementType.clear();
        namedValueArraySize.clear();
        namedValueArrayElementType.clear();
        namedValueClosureSignature.clear();
        namedValueSharedType.clear();
        namedValueEnumType.clear();
        namedValueWeakType.clear();
        sharedScopeStack.clear();
        loopSharedScopeDepth.clear();
        ownScopeStack.clear();
        loopOwnScopeDepth.clear();
        CollectionStateScope collectionState(*this);
        if (!beginCollectionFunction(fn.returnType, fn.params)) {
            currentFnRetType = prevFnRetType;
            return nullptr;
        }

        auto argIt = llvmFn->args().begin();
        if (fn.isMethod) {
            argIt->setName("self");
            namedValues["self"] = &*argIt;
            // An impl block's Self type can now be an enum too
            // (LANGUAGE_GAPS.md's generic-impl-methods work - `impl<T>
            // Option2<T> { ... }`), not just a struct - this used to
            // unconditionally assume struct, which silently left an
            // enum-typed `self` out of namedValueEnumType entirely
            // (compileMatch's inferEnumTypeName(self) would find nothing,
            // wrongly demanding a `_` catch-all arm even for an otherwise-
            // exhaustive match on self).
            if (enumVariantIndex.count(fn.selfTypeName)) {
                namedValueEnumType["self"] = fn.selfTypeName;
            } else {
                namedValueStructType["self"] = fn.selfTypeName;
            }
            ++argIt;
        }
        for (auto& p : fn.params) {
            argIt->setName(p.name);
            namedValues[p.name] = &*argIt;
            if (auto structName = resolveStructTypeName(p.type)) {
                namedValueStructType[p.name] = *structName;
            }
            // Enum-typed parameter (LANGUAGE_GAPS.md's algebraic-data-types
            // work) - same "opaque pointer erases identity" reasoning as
            // namedValueStructType right above.
            if (auto enumName = resolveEnumTypeName(p.type)) {
                namedValueEnumType[p.name] = *enumName;
            }
            // Interface-typed parameter (a fat pointer at the ABI level,
            // per resolveType) - record it the same way namedValueStructType
            // does for concrete structs, so a method call on this parameter
            // inside the function body (compileMethodCall) dispatches
            // through the vtable instead of failing "unknown struct type".
            if (auto ifaceName = resolveInterfaceName(p.type)) {
                namedValueInterfaceType[p.name] = *ifaceName;
            }
            if (p.type && p.type->isRawPointer) {
                namedValueRawPointeeType[p.name] = p.type->name;
            }
            if (p.type && p.type->name == "Array" && !recordArrayBinding(p.name, p.type)) {
                currentFnRetType = prevFnRetType;
                return nullptr;
            }
            ++argIt;
        }

        llvm::BasicBlock* bb = llvm::BasicBlock::Create(context, "entry", llvmFn);
        builder.SetInsertPoint(bb);
        blockTerminated = false;

        for (auto& p : fn.params) {
            if (const TypeExpr* refType = resolveRefinementType(p.type)) {
                emitRefinementCheck(namedValues[p.name], refType, p.name, llvmFn);
            }
        }

        llvm::Value* prevCoroHandle = currentCoroHandle;
        llvm::Value* prevPromiseAlloc = currentPromiseAlloc;
        llvm::Value* prevCoroId = currentCoroId;
        llvm::BasicBlock* prevCleanupBB = currentCleanupBB;

        if (isCoro) {
            llvm::Function* coroIdFn = llvm::Intrinsic::getDeclaration(&module, llvm::Intrinsic::coro_id);
            llvm::Function* coroSizeFn = llvm::Intrinsic::getDeclaration(&module, llvm::Intrinsic::coro_size, {llvm::Type::getInt64Ty(context)});
            llvm::Function* coroBeginFn = llvm::Intrinsic::getDeclaration(&module, llvm::Intrinsic::coro_begin);

            llvm::Value* nullPtr = llvm::ConstantPointerNull::get(llvm::PointerType::getUnqual(context));
            currentPromiseAlloc = builder.CreateAlloca(getPromiseType(), nullptr, "promise");
            llvm::Value* promiseI8 = currentPromiseAlloc;

            currentCoroId = builder.CreateCall(coroIdFn, { builder.getInt32(32), promiseI8, nullPtr, nullPtr });
            llvm::Value* coroSize = builder.CreateCall(coroSizeFn);
            
            llvm::FunctionCallee mallocFn = module.getOrInsertFunction("malloc", 
                llvm::FunctionType::get(llvm::PointerType::getUnqual(context), {llvm::Type::getInt64Ty(context)}, false));
            llvm::Value* frameAlloc = builder.CreateCall(mallocFn, {coroSize});
            
            currentCoroHandle = builder.CreateCall(coroBeginFn, {currentCoroId, frameAlloc});
            currentCleanupBB = llvm::BasicBlock::Create(context, "cleanup", llvmFn);
            currentSuspendBB = llvm::BasicBlock::Create(context, "suspend", llvmFn);
        }

        llvm::Value* result = compileExpr(fn.body);
        if (!blockTerminated && result && !endCollectionFunction(result)) result = nullptr;

        if (!blockTerminated) {
            if (isCoro) {
                if (result) {
                    llvm::Value* retPtr = builder.CreateStructGEP(getPromiseType(), currentPromiseAlloc, 3);
                    builder.CreateStore(coerceToType(result, llvm::Type::getDoubleTy(context)), retPtr);
                }
                
                llvm::BasicBlock* finalSuspendBB = llvm::BasicBlock::Create(context, "final_suspend", llvmFn);
                builder.CreateBr(finalSuspendBB);
                builder.SetInsertPoint(finalSuspendBB);
                
                llvm::Function* coroSaveFn = llvm::Intrinsic::getDeclaration(&module, llvm::Intrinsic::coro_save);
                llvm::Value* saveToken = builder.CreateCall(coroSaveFn, {currentCoroHandle});
                
                llvm::Function* coroSuspendFn = llvm::Intrinsic::getDeclaration(&module, llvm::Intrinsic::coro_suspend);
                llvm::Value* suspendResult = builder.CreateCall(coroSuspendFn, {saveToken, builder.getInt1(true)});
                
                llvm::SwitchInst* sw = builder.CreateSwitch(suspendResult, currentSuspendBB, 2);
                sw->addCase(builder.getInt8(0), currentCleanupBB);
                sw->addCase(builder.getInt8(1), currentCleanupBB);
                
                blockTerminated = true;
            } else {
                if (declaredRetType->isVoidTy()) {
                    builder.CreateRetVoid();
                } else if (result) {
                    builder.CreateRet(coerceToType(result, declaredRetType));
                } else {
                    Diag() << "frust: codegen error: function '" << fn.name << "' has no return value\n";
                    llvmFn->eraseFromParent();
                    return nullptr;
                }
            }
        }

        if (isCoro) {
            builder.SetInsertPoint(currentCleanupBB);
            
            llvm::Function* coroFreeFn = llvm::Intrinsic::getDeclaration(&module, llvm::Intrinsic::coro_free);
            llvm::Value* memToFree = builder.CreateCall(coroFreeFn, {currentCoroId, currentCoroHandle});
            
            llvm::BasicBlock* freeBB = llvm::BasicBlock::Create(context, "freeBB", llvmFn);
            llvm::BasicBlock* endBB = llvm::BasicBlock::Create(context, "endBB", llvmFn);
            
            llvm::Value* isNull = builder.CreateICmpEQ(memToFree, llvm::ConstantPointerNull::get(llvm::PointerType::getUnqual(context)));
            builder.CreateCondBr(isNull, endBB, freeBB);
            
            builder.SetInsertPoint(freeBB);
            llvm::FunctionCallee freeFn = module.getOrInsertFunction("free", 
                llvm::FunctionType::get(llvm::Type::getVoidTy(context), {llvm::PointerType::getUnqual(context)}, false));
            builder.CreateCall(freeFn, {memToFree});
            builder.CreateBr(endBB);
            
            builder.SetInsertPoint(endBB);
            llvm::Function* coroEndFn = llvm::Intrinsic::getDeclaration(&module, llvm::Intrinsic::coro_end);
            builder.CreateCall(coroEndFn, {currentCoroHandle, builder.getInt1(false), llvm::ConstantTokenNone::get(context)});
            builder.CreateRet(currentCoroHandle);
            
            builder.SetInsertPoint(currentSuspendBB);
            builder.CreateBr(endBB);
        }

        currentCoroHandle = prevCoroHandle;
        currentPromiseAlloc = prevPromiseAlloc;
        currentCoroId = prevCoroId;
        currentCleanupBB = prevCleanupBB;
        currentFnRetType = prevFnRetType;

        std::string errMsg;
        llvm::raw_string_ostream os(errMsg);
        if (llvm::verifyFunction(*llvmFn, &os)) {
            Diag() << "frust: LLVM verification failed for '" << fn.name << "': " << os.str() << "\n";
            llvmFn->eraseFromParent();
            return nullptr;
        }
        
        // If this is the entry function, synthesize a standard C main that calls it
        if (fn.isEntry) {
            llvm::FunctionType* mainFt = llvm::FunctionType::get(llvm::Type::getInt32Ty(context), false);
            llvm::Function* cMainFn = llvm::Function::Create(mainFt, llvm::Function::ExternalLinkage, "main", module);
            llvm::BasicBlock* mainBb = llvm::BasicBlock::Create(context, "entry", cMainFn);
            builder.SetInsertPoint(mainBb);
            
            llvm::Value* retVal = builder.CreateCall(llvmFn);
            if (llvmFn->getReturnType()->isVoidTy()) {
                builder.CreateRet(builder.getInt32(0));
            } else {
                builder.CreateRet(coerceToType(retVal, llvm::Type::getInt32Ty(context)));
            }
        }
        
        return llvmFn;
    }

    // For the REPL: wraps a single bare top-level statement (`dist / time`,
    // `let x = 5`, ...) in a zero-arg function that always returns f64 -
    // there's no declared signature to work from for a bare statement, and
    // "show REPL results as a double" is a simple, honest v1 choice rather
    // than trying to infer a real return type ahead of compiling the body.
    llvm::Function* compileAnonymous(const std::string& name, const Expr* body) {
        llvm::Type* retType = llvm::Type::getDoubleTy(context);
        llvm::FunctionType* ft = llvm::FunctionType::get(retType, {}, false);
        llvm::Function* llvmFn = llvm::Function::Create(ft, llvm::Function::ExternalLinkage, name, module);

        llvm::Type* prevFnRetType = currentFnRetType;
        currentFnRetType = retType;

        llvm::BasicBlock* bb = llvm::BasicBlock::Create(context, "entry", llvmFn);
        builder.SetInsertPoint(bb);
        blockTerminated = false;
        sharedScopeStack.clear();
        loopSharedScopeDepth.clear();
        ownScopeStack.clear();
        loopOwnScopeDepth.clear();
        CollectionStateScope collectionState(*this);
        beginCollectionFunction(nullptr, {});

        llvm::Value* result = compileExpr(body);
        if (!blockTerminated && result) endCollectionFunction(result);
        currentFnRetType = prevFnRetType;
        if (!blockTerminated) {
            if (!result) {
                Diag() << "frust: codegen error: expression produced no value\n";
                llvmFn->eraseFromParent();
                return nullptr;
            }
            builder.CreateRet(coerceToType(result, retType));
        }

        std::string errMsg;
        llvm::raw_string_ostream os(errMsg);
        if (llvm::verifyFunction(*llvmFn, &os)) {
            Diag() << "frust: LLVM verification failed: " << os.str() << "\n";
            llvmFn->eraseFromParent();
            return nullptr;
        }
        return llvmFn;
    }
};

} // namespace frust
