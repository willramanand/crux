// Run-time binding of the libclang C API for `crux bind-c` (R6a.9, D984). crux never links
// libclang: bind-c loads the configured absolute CRUX_LIBCLANG_LIBRARY (or the absolute path in
// CRUX_LIBCLANG) on first use. No other subcommand reaches this file, so they never load it.
// The declarations mirror the stable clang-c/Index.h ABI (struct layouts + enum values), so the
// build needs no libclang headers.
#pragma once

#include <filesystem>
#include <string>

namespace crux::bind_c {
// clang-c/Index.h types (layout-compatible subset).
struct CXString {
    const void* data;
    unsigned private_flags;
};
struct CXCursor {
    int kind;
    int xdata;
    const void* data[3];
};
struct CXType {
    int kind;
    void* data[2];
};
struct CXSourceLocation {
    const void* ptr_data[2];
    unsigned int_data;
};
using CXIndex = void*;
using CXTranslationUnit = struct CXTranslationUnitImpl*;
using CXFile = void*;
using CXDiagnostic = void*;
using CXClientData = void*;
using CXEvalResult = void*;
struct CXUnsavedFile {
    const char* Filename;
    const char* Contents;
    unsigned long Length; // NOLINT(google-runtime-int): clang-c ABI
};
struct CXSourceRange {
    const void* ptr_data[2];
    unsigned begin_int_data;
    unsigned end_int_data;
};
struct CXToken {
    unsigned int_data[4];
    void* ptr_data;
};
enum CXChildVisitResult { CXChildVisit_Break, CXChildVisit_Continue, CXChildVisit_Recurse };
using CXCursorVisitor = CXChildVisitResult (*)(CXCursor, CXCursor, CXClientData);
using CXInclusionVisitor = void (*)(CXFile, CXSourceLocation*, unsigned, CXClientData);

// Cursor / type kinds and flags used by bind-c (values fixed by the libclang C ABI).
enum : int {
    CXCursor_StructDecl = 2,
    CXCursor_UnionDecl = 3,
    CXCursor_EnumDecl = 5,
    CXCursor_FieldDecl = 6,
    CXCursor_EnumConstantDecl = 7,
    CXCursor_FunctionDecl = 8,
    CXCursor_VarDecl = 9,
    CXCursor_ParmDecl = 10,
    CXCursor_TypedefDecl = 20,
    CXCursor_MacroDefinition = 501,
    CXCursor_MacroExpansion = 502,
};
enum : int {
    CXType_Invalid = 0,
    CXType_Void = 2,
    CXType_Bool = 3,
    CXType_Char_U = 4,
    CXType_UChar = 5,
    CXType_UShort = 8,
    CXType_UInt = 9,
    CXType_ULong = 10,
    CXType_ULongLong = 11,
    CXType_UInt128 = 12,
    CXType_Char_S = 13,
    CXType_SChar = 14,
    CXType_WChar = 15,
    CXType_Short = 16,
    CXType_Int = 17,
    CXType_Long = 18,
    CXType_LongLong = 19,
    CXType_Int128 = 20,
    CXType_Float = 21,
    CXType_Double = 22,
    CXType_Pointer = 101,
    CXType_Record = 105,
    CXType_Enum = 106,
    CXType_Typedef = 107,
    CXType_FunctionNoProto = 110,
    CXType_FunctionProto = 111,
    CXType_ConstantArray = 112,
    CXType_Vector = 113,
    CXType_IncompleteArray = 114,
    CXType_Elaborated = 119,
    CXType_Attributed = 163,
    CXType_ExtVector = 176,
};
enum : int {
    CXCallingConv_C = 1,
    CXCallingConv_X86StdCall = 2,
    CXCallingConv_X86FastCall = 3,
    CXCallingConv_Win64 = 10,
    CXCallingConv_X86_64SysV = 11,
    CXCallingConv_X86VectorCall = 12
};
enum : unsigned {
    CXTranslationUnit_DetailedPreprocessingRecord = 0x01,
    CXTranslationUnit_SkipFunctionBodies = 0x40,
    CXTranslationUnit_IncludeAttributedTypes = 0x1000,
};
enum : int { CXEval_Int = 1, CXEval_Float = 2 };
enum : int { CXDiagnostic_Error = 3 };

struct LibClang {
// The arguments are a type, a member name and a parameter list: none can be parenthesized.
// NOLINTNEXTLINE(bugprone-macro-parentheses)
#define CRUX_CLANG_FN(result, name, params) result(*name) params = nullptr;
#include "bind_c/libclang.def"
#undef CRUX_CLANG_FN
};

// The table for CRUX_LIBCLANG (absolute path) or the configured CRUX_LIBCLANG_LIBRARY, loaded
// once. Returns null and sets `error` ("cannot load libclang <p>: <os error>", "libclang <p>
// lacks <sym>", "libclang is not configured ...") on failure.
const LibClang* libclang(std::string& error);
// The library path libclang() loads (CRUX_LIBCLANG, else the configured one; may be empty).
// R6a.9c: its identity is part of the bind-c cache key, checked without loading it.
std::filesystem::path libclang_path();
} // namespace crux::bind_c
