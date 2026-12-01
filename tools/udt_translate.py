#!/usr/bin/env python3
"""
UDT Source-to-Source Translator for IPO_OS (Option B).
Parses standard C via Clang's typed JSON AST (`clang -Xclang -ast-dump=json`)
and emits standard C11/GNU11 using udt_runtime.h without modifying GCC/Clang/LLVM.
"""

import json
import os
import re
import subprocess
import sys

UDT_KINDS = {
    "bool": ("UDT_KIND_BOOL", 1, False, False),
    "_Bool": ("UDT_KIND_BOOL", 1, False, False),
    "signed char": ("UDT_KIND_SCHAR", 1, True, False),
    "char": ("UDT_KIND_CHAR", 1, True, False),
    "unsigned char": ("UDT_KIND_UCHAR", 1, False, False),
    "wchar_t": ("UDT_KIND_WCHAR", 4, True, False),
    "char8_t": ("UDT_KIND_CHAR8", 1, False, False),
    "char16_t": ("UDT_KIND_CHAR16", 2, False, False),
    "char32_t": ("UDT_KIND_CHAR32", 4, False, False),
    "short": ("UDT_KIND_SHORT", 2, True, False),
    "short int": ("UDT_KIND_SHORT", 2, True, False),
    "signed short": ("UDT_KIND_SHORT", 2, True, False),
    "unsigned short": ("UDT_KIND_USHORT", 2, False, False),
    "unsigned short int": ("UDT_KIND_USHORT", 2, False, False),
    "int": ("UDT_KIND_INT", 4, True, False),
    "signed": ("UDT_KIND_INT", 4, True, False),
    "signed int": ("UDT_KIND_INT", 4, True, False),
    "unsigned": ("UDT_KIND_UINT", 4, False, False),
    "unsigned int": ("UDT_KIND_UINT", 4, False, False),
    "long": ("UDT_KIND_LONG", 4, True, False),
    "long int": ("UDT_KIND_LONG", 4, True, False),
    "signed long": ("UDT_KIND_LONG", 4, True, False),
    "unsigned long": ("UDT_KIND_ULONG", 4, False, False),
    "unsigned long int": ("UDT_KIND_ULONG", 4, False, False),
    "long long": ("UDT_KIND_LLONG", 8, True, False),
    "long long int": ("UDT_KIND_LLONG", 8, True, False),
    "signed long long": ("UDT_KIND_LLONG", 8, True, False),
    "unsigned long long": ("UDT_KIND_ULLONG", 8, False, False),
    "unsigned long long int": ("UDT_KIND_ULLONG", 8, False, False),
    "size_t": ("UDT_KIND_SIZE", 8, False, False),
    "ptrdiff_t": ("UDT_KIND_PTRDIFF", 8, True, False),
    "ssize_t": ("UDT_KIND_SSIZE", 8, True, False),
    "int8_t": ("UDT_KIND_INT8", 1, True, False),
    "uint8_t": ("UDT_KIND_UINT8", 1, False, False),
    "int16_t": ("UDT_KIND_INT16", 2, True, False),
    "uint16_t": ("UDT_KIND_UINT16", 2, False, False),
    "int32_t": ("UDT_KIND_INT32", 4, True, False),
    "uint32_t": ("UDT_KIND_UINT32", 4, False, False),
    "int64_t": ("UDT_KIND_INT64", 8, True, False),
    "uint64_t": ("UDT_KIND_UINT64", 8, False, False),
    "int_least8_t": ("UDT_KIND_INT8", 1, True, False),
    "uint_least8_t": ("UDT_KIND_UINT8", 1, False, False),
    "int_least16_t": ("UDT_KIND_INT16", 2, True, False),
    "uint_least16_t": ("UDT_KIND_UINT16", 2, False, False),
    "int_least32_t": ("UDT_KIND_INT32", 4, True, False),
    "uint_least32_t": ("UDT_KIND_UINT32", 4, False, False),
    "int_least64_t": ("UDT_KIND_INT64", 8, True, False),
    "uint_least64_t": ("UDT_KIND_UINT64", 8, False, False),
    "int_fast8_t": ("UDT_KIND_INT8", 1, True, False),
    "uint_fast8_t": ("UDT_KIND_UINT8", 1, False, False),
    "int_fast16_t": ("UDT_KIND_INT16", 2, True, False),
    "uint_fast16_t": ("UDT_KIND_UINT16", 2, False, False),
    "int_fast32_t": ("UDT_KIND_INT32", 4, True, False),
    "uint_fast32_t": ("UDT_KIND_UINT32", 4, False, False),
    "int_fast64_t": ("UDT_KIND_INT64", 8, True, False),
    "uint_fast64_t": ("UDT_KIND_UINT64", 8, False, False),
    "intmax_t": ("UDT_KIND_INT64", 8, True, False),
    "uintmax_t": ("UDT_KIND_UINT64", 8, False, False),
    "intptr_t": ("UDT_KIND_PTRDIFF", 8, True, False),
    "uintptr_t": ("UDT_KIND_SIZE", 8, False, False),
    "__int128": ("UDT_KIND_INT128", 16, True, False),
    "unsigned __int128": ("UDT_KIND_UINT128", 16, False, False),
    "_Float16": ("UDT_KIND_FLOAT16", 2, True, True),
    "float": ("UDT_KIND_FLOAT", 4, True, True),
    "_Float32": ("UDT_KIND_FLOAT", 4, True, True),
    "double": ("UDT_KIND_DOUBLE", 8, True, True),
    "_Float64": ("UDT_KIND_DOUBLE", 8, True, True),
    "long double": ("UDT_KIND_LDOUBLE", 16, True, True),
    "__float128": ("UDT_KIND_FLOAT128", 16, True, True),
    "_Float128": ("UDT_KIND_FLOAT128", 16, True, True),
}

NEVER_UDT = {"void"}

BIN_OP_FN = {
    "+": "udt_add",
    "-": "udt_sub",
    "*": "udt_mul",
    "/": "udt_div",
    "%": "udt_mod",
    "&": "udt_bit_and",
    "|": "udt_bit_or",
    "^": "udt_bit_xor",
    "<<": "udt_shl",
    ">>": "udt_shr",
}

CMP_OP_FN = {
    "==": "udt_eq",
    "!=": "udt_ne",
    "<": "udt_lt",
    "<=": "udt_le",
    ">": "udt_gt",
    ">=": "udt_ge",
}

COMP_OP_FN = {
    "+=": "udt_add_assign",
    "-=": "udt_sub_assign",
    "*=": "udt_mul_assign",
    "/=": "udt_div_assign",
    "%=": "udt_mod_assign",
    "&=": "udt_and_assign",
    "|=": "udt_or_assign",
    "^=": "udt_xor_assign",
    "<<=": "udt_shl_assign",
    ">>=": "udt_shr_assign",
}


def strip_qualifiers(qt: str) -> str:
    qt = qt.strip()
    for q in ("const ", "volatile ", "restrict ", "__restrict "):
        while qt.startswith(q):
            qt = qt[len(q):].strip()
    return qt


def get_udt_kind(type_obj, typedef_map=None):
    if not type_obj:
        return None
    for key in ("qualType", "desugaredQualType"):
        qt = strip_qualifiers(type_obj.get(key, ""))
        if typedef_map:
            seen = set()
            while qt in typedef_map and qt not in UDT_KINDS and qt not in seen:
                seen.add(qt)
                qt = strip_qualifiers(typedef_map[qt])
        if qt in NEVER_UDT or "*" in qt or "[" in qt or "(" in qt:
            continue
        if qt in UDT_KINDS:
            return UDT_KINDS[qt][0]
    return None


def is_pointer_type(type_obj):
    if not type_obj:
        return False
    qt = type_obj.get("qualType", "")
    return "*" in qt or "[" in qt


def parse_array_type(type_obj, typedef_map=None):
    if not type_obj:
        return None
    for key in ("qualType", "desugaredQualType"):
        qt = type_obj.get(key, "")
        m = re.match(r"^(.+?)\s*\[(\d+)\]$", qt)
        if m:
            elem_qt = strip_qualifiers(m.group(1))
            if typedef_map:
                seen = set()
                while elem_qt in typedef_map and elem_qt not in UDT_KINDS and elem_qt not in seen:
                    seen.add(elem_qt)
                    elem_qt = strip_qualifiers(typedef_map[elem_qt])
            count = int(m.group(2))
            if elem_qt in UDT_KINDS:
                return UDT_KINDS[elem_qt][0], count
    return None


def is_bool_type(type_obj):
    if not type_obj:
        return False
    qt = strip_qualifiers(type_obj.get("qualType", ""))
    return qt in ("bool", "_Bool")


class Translator:
    def __init__(self, src_path, src_text, ast, big_lits=None):
        self.src_path = os.path.abspath(src_path)
        self.src_text = src_text
        self.ast = ast
        self.big_lits = big_lits or {}
        self.translated_funcs = set()
        self.func_ret_udt = {}
        self.func_ret_uk = {}
        self.struct_udt_fields = {}
        self.record_by_id = {}
        self.record_udt_keys = {}
        self.record_all_fields = {}
        self.global_inits = []
        self.typedef_map = {}
        self.udt_vars = set()
        self.udt_array_vars = set()
        self.udt_ptr_vars = set()
        self.temp_counter = 0

    def in_main_file(self, node):
        loc = node.get("loc", {})
        if "file" in loc:
            return os.path.abspath(loc["file"]) == self.src_path
        rng = node.get("range", {}).get("begin", {})
        if "file" in rng:
            return os.path.abspath(rng["file"]) == self.src_path
        # Inherit from parent when loc omits file (Clang omits repeated file)
        return not node.get("isImplicit", False)

    def raw_slice(self, node):
        rng = node.get("range", {})
        b = rng.get("begin", {}).get("offset")
        e = rng.get("end", {}).get("offset")
        tok_len = rng.get("end", {}).get("tokLen", 0)
        if b is not None and e is not None:
            return self.src_text[b : e + tok_len]
        return None

    def _resolve_ret_udt_kind(self, node):
        t = node.get("type", {})
        for key in ("qualType", "desugaredQualType"):
            full_qt = t.get(key, "")
            if "(" not in full_qt or re.search(r"\(\s*\*", full_qt):
                continue
            ret_qt = strip_qualifiers(full_qt.split("(")[0])
            seen = set()
            while ret_qt in self.typedef_map and ret_qt not in UDT_KINDS and ret_qt not in seen:
                seen.add(ret_qt)
                ret_qt = strip_qualifiers(self.typedef_map[ret_qt])
            if ret_qt in UDT_KINDS:
                return UDT_KINDS[ret_qt][0]
        return None

    def collect_decls(self):
        cur_in_main = False
        for node in self.ast.get("inner", []):
            loc = node.get("loc", {})
            if "file" in loc:
                cur_in_main = (os.path.abspath(loc["file"]) == self.src_path)
            elif "includedFrom" in loc:
                cur_in_main = False
            if not cur_in_main or node.get("isImplicit"):
                continue
            if node.get("kind") == "TypedefDecl":
                tname = node.get("name")
                tqt = strip_qualifiers(node.get("type", {}).get("qualType", ""))
                if tname and tqt:
                    self.typedef_map[tname] = tqt
            elif node.get("kind") == "FunctionDecl":
                name = node.get("name")
                self.translated_funcs.add(name)
                rk = self._resolve_ret_udt_kind(node)
                self.func_ret_udt[name] = (name != "main" and rk is not None)
                if rk:
                    self.func_ret_uk[name] = rk

    def translate(self):
        self.collect_decls()
        out = [
            "/* Generated by IPO_OS UDT Source-to-Source Translator (Option B) */",
            '#include "udt_runtime.h"',
            "#include <stdbool.h>",
            "#include <stddef.h>",
            "#include <stdint.h>",
            "#include <stdio.h>",
            "#include <stdlib.h>",
            "#include <string.h>",
            "",
            "static inline uintptr_t _udt_syscall_pack(udt_temp_pool_t *pool, udt_val_t v, bool prefer_pkt) {",
            "    if (!v.is_float && v.kind != UDT_KIND_BOOL) {",
            "        int64_t i64 = 0;",
            "        uint64_t u64 = 0;",
            "        if (udt_to_i64_checked(v, &i64)) {",
            "            if (!prefer_pkt || (i64 >= -2147483648LL && i64 <= 2147483647LL)) {",
            "                if (sizeof(uintptr_t) >= 8 || (i64 >= -2147483648LL && i64 <= 2147483647LL))",
            "                    return (uintptr_t)i64;",
            "            }",
            "        } else if (!v.is_signed && udt_to_u64_checked(v, &u64)) {",
            "            if (!prefer_pkt && (sizeof(uintptr_t) >= 8 || u64 <= 0xFFFFFFFFULL))",
            "                return (uintptr_t)u64;",
            "        }",
            "    }",
            "    uint8_t *pkt = NULL;",
            "    size_t plen = 0;",
            "    if (udt_serialize(v, &pkt, &plen) && pkt) {",
            "        udt_val_t wrap;",
            "        memset(&wrap, 0, sizeof(wrap));",
            "        wrap.kind = UDT_KIND_INT;",
            "        wrap.cell_bytes = 1u;",
            "        wrap.cell_count = 2u;",
            "        wrap.cells = pkt;",
            "        udt_pool_push(pool, wrap);",
            "        return (uintptr_t)pkt;",
            "    }",
            "    return (uintptr_t)udt_to_i64_abi(v);",
            "}",
            "static void _udt_init_globals(void);",
            "",
        ]
        cur_in_main = False
        for node in self.ast.get("inner", []):
            loc = node.get("loc", {})
            if "file" in loc:
                cur_in_main = (os.path.abspath(loc["file"]) == self.src_path)
            elif "includedFrom" in loc:
                cur_in_main = False
            if not cur_in_main or node.get("isImplicit"):
                continue
            k = node.get("kind")
            if k == "RecordDecl":
                rec_s = self.emit_record(node)
                if rec_s:
                    out.append(rec_s)
            elif k == "VarDecl":
                if node.get("name", "") in self.big_lits:
                    continue
                out.append(self.emit_var_decl(node, is_global=True) + ";")
            elif k == "FunctionDecl":
                out.append(self.emit_func(node))
            elif k == "TypedefDecl":
                td_s = self.emit_typedef(node)
                if td_s:
                    out.append(td_s)

        ctor_lines = [
            "__attribute__((constructor)) static void _udt_init_globals(void) {",
            "    static bool _done = false;",
            "    if (_done) return;",
            "    _done = true;",
            "    udt_temp_pool_t _udt_pool __attribute__((cleanup(udt_pool_destroy)));",
            "    udt_pool_init(&_udt_pool);",
            "    (void)_udt_pool;",
        ]
        for gl in self.global_inits:
            ctor_lines.append("    " + gl)
        ctor_lines.append("}")
        out.append("\n".join(ctor_lines))
        return "\n".join(out) + "\n"

    def _emit_struct_helpers(self, c_type, rec_key, udt_fields):
        init_lines = ["    memset(s, 0, sizeof(*s));"]
        dest_lines = []
        for fn, uk, arr in udt_fields:
            if arr:
                el_uk, cnt = arr
                init_lines.append(f"    udt_init_array(s->{fn}, {cnt}u, {el_uk});")
                dest_lines.append(f"    udt_destroy_array(s->{fn}, {cnt}u);")
            else:
                init_lines.append(f"    udt_val_init(&s->{fn}, {uk});")
                dest_lines.append(f"    udt_val_destroy(&s->{fn});")
        return (
            f"\nstatic inline void udt_init_{rec_key}({c_type} *s) {{\n"
            + "\n".join(init_lines)
            + "\n}"
            + f"\nstatic inline void udt_destroy_{rec_key}({c_type} *s) {{\n"
            + "\n".join(dest_lines)
            + "\n}"
        )

    def _find_owned_tag_id(self, node):
        if isinstance(node, dict):
            ot = node.get("ownedTagDecl")
            if isinstance(ot, dict) and ot.get("id"):
                return ot["id"]
            for ch in node.get("inner", []):
                found = self._find_owned_tag_id(ch)
                if found:
                    return found
        return None

    def emit_typedef(self, node):
        tname = node.get("name", "")
        oid = self._find_owned_tag_id(node)
        if oid and oid in self.record_by_id:
            tag, rname, fields, udt_fields, all_fields = self.record_by_id[oid]
            if not rname:
                rec_key = f"td_{tname}"
                res = f"typedef {tag} {{\n" + "\n".join(fields) + f"\n}} {tname};"
                self.record_all_fields[rec_key] = all_fields
                if udt_fields:
                    self.struct_udt_fields[rec_key] = udt_fields
                    self.record_udt_keys[tname] = rec_key
                    self.record_udt_keys[f"{tag} {tname}"] = rec_key
                    res += self._emit_struct_helpers(tname, rec_key, udt_fields)
                return res
            res = f"typedef {tag} {rname} {tname};"
            orig_key = f"{tag}_{rname}"
            if orig_key in self.record_all_fields:
                self.record_all_fields[tname] = self.record_all_fields[orig_key]
            if f"{tag} {rname}" in self.record_udt_keys:
                self.record_udt_keys[tname] = self.record_udt_keys[f"{tag} {rname}"]
            return res

        tqt = strip_qualifiers(node.get("type", {}).get("qualType", ""))
        seen = set()
        cur = tqt
        while cur in self.typedef_map and cur not in UDT_KINDS and cur not in self.record_udt_keys and cur not in seen:
            seen.add(cur)
            cur = strip_qualifiers(self.typedef_map[cur])
        if cur in UDT_KINDS:
            return f"typedef udt_val_t {tname};"
        if cur in self.record_udt_keys:
            self.record_udt_keys[tname] = self.record_udt_keys[cur]
        sl = self.raw_slice(node)
        return (sl + ";") if sl else ""

    def emit_record(self, node):
        tag = node.get("tagUsed", "struct")
        name = node.get("name", "")
        if not node.get("completeDefinition"):
            return f"{tag} {name};" if name else ""
        fields = []
        udt_fields = []
        all_fields = []
        for ch in node.get("inner", []):
            if ch.get("kind") == "FieldDecl":
                fname = ch.get("name", "")
                fty = ch.get("type", {})
                arr = parse_array_type(fty, self.typedef_map)
                uk = None if arr else get_udt_kind(fty, self.typedef_map)
                if arr:
                    el_uk, cnt = arr
                    fields.append(f"    udt_val_t {fname}[{cnt}];")
                    udt_fields.append((fname, None, arr))
                    all_fields.append((fname, None, arr))
                elif uk:
                    fields.append(f"    udt_val_t {fname};")
                    udt_fields.append((fname, uk, None))
                    all_fields.append((fname, uk, None))
                else:
                    qt = fty.get("qualType", "int")
                    fields.append(f"    {qt} {fname};")
                    all_fields.append((fname, None, None))
        rec_id = node.get("id")
        if rec_id:
            self.record_by_id[rec_id] = (tag, name, fields, udt_fields, all_fields)
        if not name:
            return ""
        rec_key = f"{tag}_{name}"
        self.record_all_fields[rec_key] = all_fields
        res = f"{tag} {name} {{\n" + "\n".join(fields) + "\n};"
        if udt_fields:
            self.struct_udt_fields[rec_key] = udt_fields
            self.record_udt_keys[f"{tag} {name}"] = rec_key
            res += self._emit_struct_helpers(f"{tag} {name}", rec_key, udt_fields)
        return res

    def _init_list_items(self, node):
        if not node or node.get("kind") != "InitListExpr":
            return []
        if "array_filler" in node:
            af = node["array_filler"]
            return af[1:] if len(af) > 1 else []
        return node.get("inner", [])

    def _base_decl_name(self, node):
        k = node.get("kind")
        if k in ("ImplicitCastExpr", "ParenExpr") and node.get("inner"):
            return self._base_decl_name(node["inner"][0])
        if k == "DeclRefExpr":
            return node.get("referencedDecl", {}).get("name", "")
        return ""

    def _is_udt_struct_expr(self, node):
        if not node:
            return False
        t = node.get("type", {})
        for key in ("qualType", "desugaredQualType"):
            qt = strip_qualifiers(t.get(key, ""))
            if qt.endswith("*"):
                qt = strip_qualifiers(qt[:-1])
            if qt in self.record_udt_keys:
                return True
        return False

    def _emits_udt_val(self, node):
        if not node:
            return False, None
        k = node.get("kind")
        if k == "ParenExpr":
            return self._emits_udt_val(node["inner"][0])
        if k == "ImplicitCastExpr":
            ck = node.get("castKind")
            inner = node["inner"][0]
            if ck in ("IntegralToBoolean", "FloatingToBoolean"):
                return True, "UDT_KIND_BOOL"
            if ck == "LValueToRValue":
                return self._emits_udt_val(inner)
            src_emits, _ = self._emits_udt_val(inner)
            uk_dst = get_udt_kind(node.get("type"), self.typedef_map)
            if src_emits and uk_dst:
                return True, uk_dst
            return src_emits, uk_dst
        if k == "CStyleCastExpr":
            uk_dst = get_udt_kind(node.get("type"), self.typedef_map)
            return (uk_dst is not None), uk_dst
        if k in ("IntegerLiteral", "FloatingLiteral", "CharacterLiteral", "CXXBoolLiteralExpr"):
            uk = get_udt_kind(node.get("type"), self.typedef_map) or ("UDT_KIND_BOOL" if k == "CXXBoolLiteralExpr" else "UDT_KIND_INT")
            return True, uk
        if k == "DeclRefExpr":
            nm = node.get("referencedDecl", {}).get("name", self.raw_slice(node) or "")
            uk = get_udt_kind(node.get("referencedDecl", {}).get("type") or node.get("type"), self.typedef_map)
            if nm in self.big_lits:
                kind_tag, _, is_u = self.big_lits[nm]
                if kind_tag == "flt":
                    return True, "UDT_KIND_LDOUBLE"
                return True, ("UDT_KIND_UINT128" if is_u else "UDT_KIND_INT")
            if nm in self.udt_vars:
                return True, uk or "UDT_KIND_INT"
            return False, None
        if k == "ArraySubscriptExpr":
            base = node["inner"][0]
            bnm = self._base_decl_name(base)
            uk = get_udt_kind(node.get("type"), self.typedef_map)
            if uk and (bnm in self.udt_array_vars or bnm in self.udt_ptr_vars or parse_array_type(base.get("type"), self.typedef_map) or self._is_udt_struct_field_array(base)):
                return True, uk
            return False, None
        if k == "MemberExpr":
            uk = get_udt_kind(node.get("type"), self.typedef_map)
            if uk and self._is_udt_struct_expr(node["inner"][0]):
                return True, uk
            return False, None
        if k == "CallExpr":
            fn_name = self.emit_expr(node["inner"][0])
            if self.func_ret_udt.get(fn_name, False):
                return True, get_udt_kind(node.get("type"), self.typedef_map) or "UDT_KIND_INT"
            return False, None
        if k == "UnaryOperator":
            op = node.get("opcode")
            sub = node["inner"][0]
            if op in ("+", "-", "~", "++", "--") and self._emits_udt_val(sub)[0]:
                return True, get_udt_kind(node.get("type"), self.typedef_map) or "UDT_KIND_INT"
            if op == "*":
                snm = self._base_decl_name(sub)
                uk = get_udt_kind(node.get("type"), self.typedef_map)
                if uk and snm in self.udt_ptr_vars:
                    return True, uk
            return False, None
        if k == "BinaryOperator":
            op = node.get("opcode")
            lhs_n, rhs_n = node["inner"][0], node["inner"][1]
            if op == "=":
                return self._emits_udt_val(lhs_n)
            if op == ",":
                return self._emits_udt_val(rhs_n)
            if op in BIN_OP_FN:
                le, luk = self._emits_udt_val(lhs_n)
                re_, ruk = self._emits_udt_val(rhs_n)
                if (le or re_) and not is_pointer_type(lhs_n.get("type")) and not is_pointer_type(rhs_n.get("type")):
                    return True, get_udt_kind(node.get("type"), self.typedef_map) or luk or ruk or "UDT_KIND_INT"
            return False, None
        if k == "CompoundAssignOperator":
            return self._emits_udt_val(node["inner"][0])
        if k == "ConditionalOperator":
            ch = node["inner"]
            le, luk = self._emits_udt_val(ch[1])
            re_, ruk = self._emits_udt_val(ch[2])
            if le or re_:
                return True, get_udt_kind(node.get("type"), self.typedef_map) or luk or ruk or "UDT_KIND_INT"
            return False, None
        return False, None

    def _is_udt_struct_field_array(self, node):
        if node.get("kind") in ("ImplicitCastExpr", "ParenExpr") and node.get("inner"):
            return self._is_udt_struct_field_array(node["inner"][0])
        if node.get("kind") == "MemberExpr":
            return self._is_udt_struct_expr(node["inner"][0]) and parse_array_type(node.get("type"), self.typedef_map) is not None
        return False

    def _wrap_as_udt(self, node, target_uk):
        e = self.emit_expr(node)
        emits_u, src_uk = self._emits_udt_val(node)
        if emits_u:
            if src_uk == target_uk:
                return e
            return f"(*udt_pool_push(&_udt_pool, udt_cast({target_uk}, {e})))"
        if target_uk in ("UDT_KIND_FLOAT16", "UDT_KIND_FLOAT", "UDT_KIND_DOUBLE", "UDT_KIND_LDOUBLE", "UDT_KIND_FLOAT128"):
            return f"udt_tmp_fld(&_udt_pool, {target_uk}, (long double)({e}))"
        if target_uk.startswith("UDT_KIND_U") or target_uk in ("UDT_KIND_SIZE", "UDT_KIND_BOOL", "UDT_KIND_CHAR8", "UDT_KIND_CHAR16", "UDT_KIND_CHAR32"):
            return f"udt_tmp_u64(&_udt_pool, {target_uk}, (uint64_t)({e}))"
        return f"udt_tmp_i64(&_udt_pool, {target_uk}, (int64_t)({e}))"

    def expr_is_udt(self, node):
        if not node:
            return False
        k = node.get("kind")
        if k == "ParenExpr":
            return self.expr_is_udt(node["inner"][0])
        if k == "ImplicitCastExpr":
            ck = node.get("castKind")
            if ck in ("IntegralToBoolean", "FloatingToBoolean"):
                return False
            if ck in ("LValueToRValue", "IntegralCast"):
                return self.expr_is_udt(node["inner"][0])
        if k == "BinaryOperator" and node.get("opcode") in ("==", "!=", "<", "<=", ">", ">=", "&&", "||"):
            return False
        if k == "UnaryOperator" and node.get("opcode") == "!":
            return False
        emits_u, _ = self._emits_udt_val(node)
        return emits_u

    def emit_func(self, node):
        name = node.get("name")
        ret_is_udt = self.func_ret_udt.get(name, False)
        ret_uk = self.func_ret_uk.get(name, "UDT_KIND_INT")
        raw_ret_qt = node.get("type", {}).get("qualType", "void").split("(")[0].strip()
        if name == "main" and self._resolve_ret_udt_kind(node) is not None:
            ret_ty = "int"
        elif ret_is_udt:
            ret_ty = "udt_val_t"
        else:
            ret_ty = raw_ret_qt
        params = []
        udt_params = []
        main_udt_argc = None
        body_node = None
        for ch in node.get("inner", []):
            ck = ch.get("kind")
            if ck == "ParmVarDecl":
                pname = ch.get("name", "")
                uk = get_udt_kind(ch.get("type"), self.typedef_map)
                if name == "main" and len(params) == 0 and uk:
                    qt = ch.get("type", {}).get("qualType", "int")
                    raw_pname = f"_udt_raw_{pname}"
                    params.append(f"{qt} {raw_pname}")
                    main_udt_argc = (pname, uk, raw_pname)
                    self.udt_vars.add(pname)
                elif uk:
                    params.append(f"udt_val_t {pname}")
                    udt_params.append(pname)
                    self.udt_vars.add(pname)
                else:
                    qt = ch.get("type", {}).get("qualType", "int")
                    for key in ("qualType", "desugaredQualType"):
                        m_ptr = re.match(r"^(.+?)\s*\*\s*$", strip_qualifiers(ch.get("type", {}).get(key, "")))
                        if m_ptr:
                            base_el = strip_qualifiers(m_ptr.group(1))
                            seen = set()
                            while base_el in self.typedef_map and base_el not in UDT_KINDS and base_el not in seen:
                                seen.add(base_el)
                                base_el = strip_qualifiers(self.typedef_map[base_el])
                            if base_el in UDT_KINDS:
                                qt = "udt_val_t *"
                                self.udt_ptr_vars.add(pname)
                                break
                    params.append(f"{qt} {pname}")
            elif ck == "CompoundStmt":
                body_node = ch
        pstr = ", ".join(params) if params else "void"
        if body_node is None:
            return f"{ret_ty} {name}({pstr});"
        body = self.emit_compound(body_node, indent=4, is_func_body=True, ret_is_udt=ret_is_udt, ret_uk=ret_uk, is_main=(name == "main"), udt_params=udt_params, main_udt_argc=main_udt_argc)
        return f"{ret_ty} {name}({pstr}) {body}"

    def emit_compound(self, node, indent=4, is_func_body=False, ret_is_udt=False, ret_uk="UDT_KIND_INT", is_main=False, udt_params=None, main_udt_argc=None):
        pad = " " * indent
        lines = ["{"]
        if is_func_body:
            if is_main:
                lines.append(f"{pad}_udt_init_globals();")
                if main_udt_argc:
                    aname, auk, raw_aname = main_udt_argc
                    lines.append(f"{pad}udt_val_t {aname} __attribute__((cleanup(udt_val_destroy))) = udt_make_i64({auk}, (int64_t){raw_aname});")
            lines.append(f"{pad}udt_temp_pool_t _udt_pool __attribute__((cleanup(udt_pool_destroy)));")
            lines.append(f"{pad}udt_pool_init(&_udt_pool);")
            lines.append(f"{pad}(void)_udt_pool;")
            for p in (udt_params or []):
                lines.append(f"{pad}udt_val_t *_udt_pguard_{p} __attribute__((cleanup(udt_val_ptr_destroy))) = &{p}; (void)_udt_pguard_{p};")
        for ch in node.get("inner", []):
            s = self.emit_stmt(ch, indent, ret_is_udt=ret_is_udt, ret_uk=ret_uk, is_main=is_main)
            if s:
                lines.append(s)
        lines.append(" " * max(0, indent - 4) + "}")
        return "\n".join(lines)

    def emit_var_decl(self, node, is_global=False):
        name = node.get("name")
        ty = node.get("type", {})
        uk = get_udt_kind(ty, self.typedef_map)
        arr_info = parse_array_type(ty, self.typedef_map)
        init_expr = None
        for ch in node.get("inner", []):
            init_expr = ch
            break

        if arr_info:
            elem_uk, count = arr_info
            self.udt_vars.add(name)
            self.udt_array_vars.add(name)
            elems = self._init_list_items(init_expr) if (init_expr and init_expr.get("kind") == "InitListExpr") else []
            if is_global:
                self.global_inits.append(f"udt_init_array({name}, {count}u, {elem_uk});")
                for idx, el_n in enumerate(elems):
                    if idx >= count or el_n.get("kind") == "ImplicitValueInitExpr":
                        continue
                    self.global_inits.append(f"udt_assign(&{name}[{idx}], {self._wrap_as_udt(el_n, elem_uk)});")
                return f"udt_val_t {name}[{count}]"
            parts = [
                f"udt_val_t {name}[{count}]",
                f"udt_init_array({name}, {count}u, {elem_uk})",
                f"udt_arr_guard_t _udt_ag_{name} __attribute__((cleanup(udt_arr_guard_destroy))) = {{ {name}, {count}u }}",
                f"(void)_udt_ag_{name}",
            ]
            for idx, el_n in enumerate(elems):
                if idx >= count or el_n.get("kind") == "ImplicitValueInitExpr":
                    continue
                parts.append(f"udt_assign(&{name}[{idx}], {self._wrap_as_udt(el_n, elem_uk)})")
            return "; ".join(parts)

        if uk:
            self.udt_vars.add(name)
            clean = "" if is_global else " __attribute__((cleanup(udt_val_destroy)))"
            if is_global:
                cb = [v[1] for v in UDT_KINDS.values() if v[0] == uk][0]
                is_s = "true" if [v[2] for v in UDT_KINDS.values() if v[0] == uk][0] else "false"
                is_f = "true" if [v[3] for v in UDT_KINDS.values() if v[0] == uk][0] else "false"
                self.global_inits.append(f"udt_val_init(&{name}, {uk});")
                if init_expr is not None:
                    self.global_inits.append(f"udt_assign(&{name}, {self._wrap_as_udt(init_expr, uk)});")
                return f"udt_val_t {name} = {{ .kind = {uk}, .cell_bytes = {cb}u, .is_signed = {is_s}, .is_float = {is_f}, .cell_count = 1u }}"
            if init_expr is None:
                return f"udt_val_t {name}{clean}; udt_val_init(&{name}, {uk})"
            iv = self._wrap_as_udt(init_expr, uk)
            return f"udt_val_t {name}{clean} = udt_clone({iv})"

        qt = ty.get("qualType", "int")
        dqt = ty.get("desugaredQualType", qt)
        # Handle pointer to UDT (including typedefs): e.g. int *ptr = &value;
        for qcand in (qt, dqt):
            m_ptr = re.match(r"^(.+?)\s*\*\s*$", strip_qualifiers(qcand))
            if m_ptr:
                base_el = strip_qualifiers(m_ptr.group(1))
                seen = set()
                while base_el in self.typedef_map and base_el not in UDT_KINDS and base_el not in seen:
                    seen.add(base_el)
                    base_el = strip_qualifiers(self.typedef_map[base_el])
                if base_el in UDT_KINDS:
                    qt = "udt_val_t *"
                    self.udt_ptr_vars.add(name)
                    break

        c_base_qt = strip_qualifiers(qt)
        rec_key = self.record_udt_keys.get(c_base_qt)
        if not rec_key:
            c_dqt = strip_qualifiers(dqt)
            rec_key = self.record_udt_keys.get(c_dqt)
        if rec_key:
            all_fields = self.record_all_fields.get(rec_key, self.record_all_fields.get(c_base_qt, []))
            field_inits = []
            if init_expr and init_expr.get("kind") == "InitListExpr":
                elems = self._init_list_items(init_expr)
                for (fn, f_uk, f_arr), val_n in zip(all_fields, elems):
                    if val_n.get("kind") == "ImplicitValueInitExpr":
                        continue
                    if f_arr:
                        el_uk, cnt = f_arr
                        for si, sel in enumerate(self._init_list_items(val_n)):
                            if si < cnt and sel.get("kind") != "ImplicitValueInitExpr":
                                field_inits.append(f"udt_assign(&{name}.{fn}[{si}], {self._wrap_as_udt(sel, el_uk)})")
                    elif f_uk:
                        field_inits.append(f"udt_assign(&{name}.{fn}, {self._wrap_as_udt(val_n, f_uk)})")
                    else:
                        field_inits.append(f"{name}.{fn} = {self.emit_expr(val_n)}")
            if is_global:
                self.global_inits.append(f"udt_init_{rec_key}(&{name});")
                for fi in field_inits:
                    self.global_inits.append(fi + ";")
                return f"{qt} {name}"
            parts = [
                f"{qt} {name} __attribute__((cleanup(udt_destroy_{rec_key})))",
                f"udt_init_{rec_key}(&{name})",
            ] + field_inits
            return "; ".join(parts)

        if init_expr is not None:
            if is_bool_type(ty):
                return f"{qt} {name} = {self.emit_cond(init_expr)}"
            return f"{qt} {name} = {self.emit_expr(init_expr)}"
        return f"{qt} {name}"

    def emit_stmt(self, node, indent=4, ret_is_udt=False, ret_uk="UDT_KIND_INT", is_main=False):
        pad = " " * indent
        k = node.get("kind")
        if k == "CompoundStmt":
            return pad + self.emit_compound(node, indent + 4, ret_is_udt=ret_is_udt, ret_uk=ret_uk, is_main=is_main)
        if k == "DeclStmt":
            parts = []
            for ch in node.get("inner", []):
                if ch.get("kind") == "VarDecl":
                    parts.append(pad + self.emit_var_decl(ch, is_global=False) + ";")
            return "\n".join(parts)
        if k == "ReturnStmt":
            inner = node.get("inner", [])
            if not inner:
                return f"{pad}return;"
            val = inner[0]
            if is_main:
                emits_u, _ = self._emits_udt_val(val)
                if emits_u or get_udt_kind(val.get("type"), self.typedef_map):
                    expr_u = self._wrap_as_udt(val, get_udt_kind(val.get("type"), self.typedef_map) or "UDT_KIND_INT")
                    return (
                        f"{pad}{{ udt_val_t _udt_ret = {expr_u}; int64_t _udt_i64 = 0; "
                        f"if (!_udt_ret.is_float && _udt_ret.kind != UDT_KIND_BOOL && udt_to_i64_checked(_udt_ret, &_udt_i64) "
                        f"&& _udt_i64 >= -2147483648LL && _udt_i64 <= 2147483647LL) return (int)_udt_i64; "
                        f"uint8_t *_udt_pkt = NULL; size_t _udt_plen = 0; "
                        f"if (udt_serialize(_udt_ret, &_udt_pkt, &_udt_plen)) return (int)(uintptr_t)_udt_pkt; "
                        f"return (int)udt_to_i64_abi(_udt_ret); }}"
                    )
                return f"{pad}return {self.emit_expr(val)};"
            if ret_is_udt:
                return f"{pad}return udt_clone({self._wrap_as_udt(val, ret_uk)});"
            return f"{pad}return {self.emit_expr(val)};"
        if k == "IfStmt":
            ch = node.get("inner", [])
            cond = self.emit_cond(ch[0])
            then_s = self.emit_stmt(ch[1], indent + 4, ret_is_udt=ret_is_udt, ret_uk=ret_uk, is_main=is_main)
            res = f"{pad}if ({cond}) {{\n{then_s}\n{pad}}}"
            if len(ch) > 2:
                else_s = self.emit_stmt(ch[2], indent + 4, ret_is_udt=ret_is_udt, ret_uk=ret_uk, is_main=is_main)
                res += f" else {{\n{else_s}\n{pad}}}"
            return res
        if k == "WhileStmt":
            ch = node.get("inner", [])
            cond = self.emit_cond(ch[0])
            body = self.emit_stmt(ch[1], indent + 4, ret_is_udt=ret_is_udt, ret_uk=ret_uk, is_main=is_main)
            return f"{pad}while ({cond}) {{\n{body}\n{pad}}}"
        if k == "ForStmt":
            ch = node.get("inner", [])
            while len(ch) < 5:
                ch.append({})
            init_n, condvar_n, cond_n, inc_n, body_n = ch[0], ch[1], ch[2], ch[3], ch[4]
            init_s = ""
            if init_n.get("kind") == "DeclStmt":
                init_s = self.emit_var_decl(init_n["inner"][0])
            elif init_n.get("kind"):
                init_s = self.emit_expr(init_n)
            cond_s = self.emit_cond(cond_n) if cond_n.get("kind") else "1"
            inc_s = self.emit_expr(inc_n) if inc_n.get("kind") else ""
            body = self.emit_stmt(body_n, indent + 4, ret_is_udt=ret_is_udt, ret_uk=ret_uk, is_main=is_main) if body_n.get("kind") else ""
            return f"{pad}{{\n{pad}    {init_s};\n{pad}    while ({cond_s}) {{\n{body}\n{pad}        {inc_s};\n{pad}    }}\n{pad}}}"
        if k == "DoStmt":
            ch = node.get("inner", [])
            body = self.emit_stmt(ch[0], indent + 4, ret_is_udt=ret_is_udt, ret_uk=ret_uk, is_main=is_main)
            cond = self.emit_cond(ch[1])
            return f"{pad}do {{\n{body}\n{pad}}} while ({cond});"
        if k == "BreakStmt":
            return f"{pad}break;"
        if k == "ContinueStmt":
            return f"{pad}continue;"
        if k == "SwitchStmt":
            ch = node.get("inner", [])
            cond = self.emit_expr(ch[0])
            if get_udt_kind(ch[0].get("type")):
                cond = f"udt_to_i64_abi({cond})"
            body = self.emit_stmt(ch[1], indent + 4, ret_is_udt=ret_is_udt, ret_uk=ret_uk, is_main=is_main)
            return f"{pad}switch ({cond}) {body}"
        if k == "CaseStmt":
            ch = node.get("inner", [])
            val = self.raw_slice(ch[0]) or "0"
            sub = self.emit_stmt(ch[-1], indent, ret_is_udt=ret_is_udt, ret_uk=ret_uk, is_main=is_main)
            return f"{pad}case {val}:\n{sub}"
        if k == "DefaultStmt":
            ch = node.get("inner", [])
            sub = self.emit_stmt(ch[0], indent, ret_is_udt=ret_is_udt, ret_uk=ret_uk, is_main=is_main)
            return f"{pad}default:\n{sub}"
        if k == "NullStmt":
            return ""
        return f"{pad}{self.emit_expr(node)};"

    def emit_cond(self, node):
        if self.expr_is_udt(node):
            return f"udt_to_bool({self.emit_expr(node)})"
        return self.emit_expr(node)

    def emit_expr_as_udt(self, node, target_uk):
        return self._wrap_as_udt(node, target_uk)

    def emit_expr(self, node):
        k = node.get("kind")
        if k == "ImplicitCastExpr":
            ck = node.get("castKind")
            inner = node["inner"][0]
            if ck == "LValueToRValue":
                return self.emit_expr(inner)
            if ck in ("IntegralToBoolean", "FloatingToBoolean"):
                if self.expr_is_udt(inner):
                    return f"udt_cast(UDT_KIND_BOOL, {self.emit_expr(inner)})"
                return f"udt_tmp_u64(&_udt_pool, UDT_KIND_BOOL, ({self.emit_expr(inner)}) ? 1ULL : 0ULL)"
            uk_dst = get_udt_kind(node.get("type"), self.typedef_map)
            src_emits, uk_src = self._emits_udt_val(inner)
            if uk_dst and not src_emits:
                return self.emit_expr(inner)
            if uk_dst and src_emits and uk_dst != uk_src:
                return f"(*udt_pool_push(&_udt_pool, udt_cast({uk_dst}, {self.emit_expr(inner)})))"
            return self.emit_expr(inner)
        if k == "CStyleCastExpr":
            inner = node["inner"][0]
            uk_dst = get_udt_kind(node.get("type"), self.typedef_map)
            inner_emits, _ = self._emits_udt_val(inner)
            if uk_dst:
                return self._wrap_as_udt(inner, uk_dst)
            if is_bool_type(node.get("type")) and inner_emits:
                return f"udt_to_bool({self.emit_expr(inner)})"
            qt = node.get("type", {}).get("qualType", "int")
            if inner_emits:
                if strip_qualifiers(qt) in ("float", "double", "long double", "_Float16", "_Float32", "_Float64", "_Float128", "__float128"):
                    return f"({qt})udt_to_fld_abi({self.emit_expr(inner)})"
                return f"({qt})udt_to_i64_abi({self.emit_expr(inner)})"
            return f"({qt})({self.emit_expr(inner)})"
        if k == "ParenExpr":
            return f"({self.emit_expr(node['inner'][0])})"
        if k == "IntegerLiteral":
            val = node.get("value", "0")
            uk = get_udt_kind(node.get("type"), self.typedef_map) or "UDT_KIND_INT"
            if uk.startswith("UDT_KIND_U") or uk in ("UDT_KIND_SIZE", "UDT_KIND_BOOL", "UDT_KIND_CHAR8", "UDT_KIND_CHAR16", "UDT_KIND_CHAR32"):
                return f"udt_tmp_u64(&_udt_pool, {uk}, {val}ULL)"
            return f"udt_tmp_i64(&_udt_pool, {uk}, {val}LL)"
        if k == "FloatingLiteral":
            val = node.get("value", "0.0")
            uk = get_udt_kind(node.get("type"), self.typedef_map) or "UDT_KIND_DOUBLE"
            if uk in ("UDT_KIND_LDOUBLE", "UDT_KIND_FLOAT128"):
                return f"udt_tmp_fld(&_udt_pool, {uk}, (long double){val}L)"
            return f"udt_tmp_f64(&_udt_pool, {uk}, (double){val})"
        if k == "CharacterLiteral":
            val = node.get("value", 0)
            return f"udt_tmp_i64(&_udt_pool, UDT_KIND_CHAR, {val}LL)"
        if k == "StringLiteral":
            return node.get("value", '""')
        if k == "CXXBoolLiteralExpr":
            return "udt_tmp_u64(&_udt_pool, UDT_KIND_BOOL, 1ULL)" if node.get("value") else "udt_tmp_u64(&_udt_pool, UDT_KIND_BOOL, 0ULL)"
        if k == "DeclRefExpr":
            nm = node.get("referencedDecl", {}).get("name", self.raw_slice(node) or "")
            if nm in self.big_lits:
                kind_tag, lit, is_u = self.big_lits[nm]
                if kind_tag == "flt":
                    uk = "UDT_KIND_LDOUBLE"
                elif is_u:
                    uk = "UDT_KIND_UINT128"
                else:
                    uk = "UDT_KIND_INT"
                return f"(*udt_pool_push(&_udt_pool, udt_from_dec_str({uk}, \"{lit}\")))"
            return nm
        if k == "MemberExpr":
            base = self.emit_expr(node["inner"][0])
            op = "->" if node.get("isArrow") else "."
            return f"{base}{op}{node.get('name')}"
        if k == "ArraySubscriptExpr":
            arr = self.emit_expr(node["inner"][0])
            idx = self.emit_expr(node["inner"][1])
            if self._emits_udt_val(node["inner"][1])[0]:
                idx = f"(size_t)udt_to_u64_abi({idx})"
            return f"{arr}[{idx}]"
        if k == "UnaryOperator":
            op = node.get("opcode")
            sub = node["inner"][0]
            se = self.emit_expr(sub)
            if op == "&":
                return f"(&{se})"
            if op == "*":
                return f"(*{se})"
            if self._emits_udt_val(sub)[0]:
                if op == "++":
                    return f"udt_post_inc(&_udt_pool, &{se})" if node.get("isPostfix") else f"udt_pre_inc(&{se})"
                if op == "--":
                    return f"udt_post_dec(&_udt_pool, &{se})" if node.get("isPostfix") else f"udt_pre_dec(&{se})"
                if op == "-":
                    return f"udt_neg(&_udt_pool, {se})"
                if op == "+":
                    return f"udt_pos(&_udt_pool, {se})"
                if op == "~":
                    return f"udt_bit_not(&_udt_pool, {se})"
                if op == "!":
                    return f"udt_not({se})"
            return f"({se}{op})" if node.get("isPostfix") else f"({op}{se})"
        if k == "BinaryOperator":
            op = node.get("opcode")
            lhs_n, rhs_n = node["inner"][0], node["inner"][1]
            le_emit, luk = self._emits_udt_val(lhs_n)
            re_emit, ruk = self._emits_udt_val(rhs_n)
            if op == "=":
                if le_emit:
                    target_uk = luk or get_udt_kind(lhs_n.get("type"), self.typedef_map) or "UDT_KIND_INT"
                    return f"udt_assign(&{self.emit_expr(lhs_n)}, {self._wrap_as_udt(rhs_n, target_uk)})"
                if is_bool_type(lhs_n.get("type")):
                    return f"({self.emit_expr(lhs_n)} = {self.emit_cond(rhs_n)})"
                return f"({self.emit_expr(lhs_n)} = {self.emit_expr(rhs_n)})"
            if op in ("&&", "||"):
                lc = self.emit_cond(lhs_n)
                rc = self.emit_cond(rhs_n)
                return f"({lc} {op} {rc})"
            if op == ",":
                return f"({self.emit_expr(lhs_n)}, {self.emit_expr(rhs_n)})"
            lhs_ptr = is_pointer_type(lhs_n.get("type"))
            rhs_ptr = is_pointer_type(rhs_n.get("type"))
            if lhs_ptr and rhs_ptr and op == "-":
                return f"udt_tmp_i64(&_udt_pool, UDT_KIND_PTRDIFF, (ptrdiff_t)(({self.emit_expr(lhs_n)}) - ({self.emit_expr(rhs_n)})))"
            if lhs_ptr and re_emit and op in ("+", "-"):
                return f"(({self.emit_expr(lhs_n)}) {op} (ptrdiff_t)udt_to_i64_abi({self.emit_expr(rhs_n)}))"
            if rhs_ptr and le_emit and op == "+":
                return f"((ptrdiff_t)udt_to_i64_abi({self.emit_expr(lhs_n)}) + ({self.emit_expr(rhs_n)}))"
            if le_emit or re_emit:
                res_uk = get_udt_kind(node.get("type"), self.typedef_map) or luk or ruk or "UDT_KIND_INT"
                wl = self._wrap_as_udt(lhs_n, res_uk) if op in BIN_OP_FN else self._wrap_as_udt(lhs_n, luk or res_uk)
                wr = self._wrap_as_udt(rhs_n, res_uk) if op in BIN_OP_FN else self._wrap_as_udt(rhs_n, ruk or res_uk)
                if op in BIN_OP_FN:
                    return f"{BIN_OP_FN[op]}(&_udt_pool, {wl}, {wr})"
                if op in CMP_OP_FN:
                    return f"{CMP_OP_FN[op]}({wl}, {wr})"
            return f"({self.emit_expr(lhs_n)} {op} {self.emit_expr(rhs_n)})"
        if k == "CompoundAssignOperator":
            op = node.get("opcode")
            lhs_n, rhs_n = node["inner"][0], node["inner"][1]
            le_emit, luk = self._emits_udt_val(lhs_n)
            if le_emit and op in COMP_OP_FN:
                return f"{COMP_OP_FN[op]}(&{self.emit_expr(lhs_n)}, {self._wrap_as_udt(rhs_n, luk or 'UDT_KIND_INT')})"
            return f"({self.emit_expr(lhs_n)} {op} {self.emit_expr(rhs_n)})"
        if k == "ConditionalOperator":
            ch = node["inner"]
            cond_s = self.emit_cond(ch[0])
            le, luk = self._emits_udt_val(ch[1])
            re_, ruk = self._emits_udt_val(ch[2])
            if le or re_:
                uk = get_udt_kind(node.get("type"), self.typedef_map) or luk or ruk or "UDT_KIND_INT"
                return f"({cond_s} ? {self._wrap_as_udt(ch[1], uk)} : {self._wrap_as_udt(ch[2], uk)})"
            return f"({cond_s} ? {self.emit_expr(ch[1])} : {self.emit_expr(ch[2])})"
        if k == "CallExpr":
            fn_n = node["inner"][0]
            fn_name = self.emit_expr(fn_n)
            raw_args = node["inner"][1:]
            args = [self.emit_expr(a) for a in raw_args]
            if fn_name in self.translated_funcs:
                adapted = []
                for a_node, a_expr in zip(raw_args, args):
                    if self._emits_udt_val(a_node)[0]:
                        adapted.append(f"udt_clone({a_expr})")
                    else:
                        adapted.append(a_expr)
                args = adapted
            elif fn_name in ("ipo_syscall", "ipo_syscall0", "ipo_syscall1", "ipo_syscall2", "ipo_syscall3", "ipo_syscall4", "ipo_syscall5", "ipo_syscall6"):
                arg0_raw = (self.raw_slice(raw_args[0]) or "") if raw_args else ""
                is_ret_sc = ("EXIT" in arg0_raw or "SET_RETURN_VALUE" in arg0_raw or "0x1002" in arg0_raw or "0x1029" in arg0_raw)
                adapted = []
                for idx, (a_node, a_expr) in enumerate(zip(raw_args, args)):
                    emits_u, _ = self._emits_udt_val(a_node)
                    if emits_u:
                        if idx == 0 or (idx == 1 and fn_name == "ipo_syscall"):
                            adapted.append(f"(uintptr_t)udt_to_u64_abi({a_expr})")
                        else:
                            prefer_pkt = is_ret_sc and not (idx == 1 and "SET_RETURN_VALUE" in arg0_raw and fn_name != "ipo_syscall") and not (idx == 2 and "SET_RETURN_VALUE" in arg0_raw and fn_name == "ipo_syscall")
                            adapted.append(f"_udt_syscall_pack(&_udt_pool, {a_expr}, {'true' if prefer_pkt else 'false'})")
                    else:
                        adapted.append(a_expr)
                args = adapted
            else:
                adapted = []
                for a_node, a_expr in zip(raw_args, args):
                    emits_u, uk_arg = self._emits_udt_val(a_node)
                    if emits_u:
                        if uk_arg in ("UDT_KIND_FLOAT16", "UDT_KIND_FLOAT", "UDT_KIND_DOUBLE", "UDT_KIND_LDOUBLE", "UDT_KIND_FLOAT128"):
                            adapted.append(f"udt_to_f64_abi({a_expr})")
                        else:
                            adapted.append(f"udt_to_i64_abi({a_expr})")
                    else:
                        adapted.append(a_expr)
                args = adapted
            return f"{fn_name}({', '.join(args)})"
        if k == "UnaryExprOrTypeTraitExpr":
            sl = self.raw_slice(node)
            return sl if sl else "0"
        sl = self.raw_slice(node)
        return sl if sl else "0"


def _preprocess_big_literals(src_text):
    big_lits = {}
    decls = []
    # Match strings/comments/preprocessor lines to skip them, or numeric literals
    tok_re = re.compile(
        r'"(?:\\.|[^"\\])*"'
        r"|'(?:\\.|[^'\\])*'"
        r"|//[^\n]*"
        r"|/\*[\s\S]*?\*/"
        r"|^[ \t]*#[^\n]*(?:\\\r?\n[^\n]*)*"
        r"|(?<![A-Za-z0-9_.])("
        r"0[xX][0-9a-fA-F]+[uUlL]*"
        r"|0[bB][01]+[uUlL]*"
        r"|(?:[0-9]+\.[0-9]*|\.[0-9]+)[eE][+-]?[0-9]+[fFlL]*"
        r"|[0-9]+[eE][+-]?[0-9]+[fFlL]*"
        r"|(?:[0-9]+\.[0-9]*|\.[0-9]+)[fFlL]*"
        r"|[0-9]+[uUlL]*"
        r")(?![A-Za-z0-9_])",
        re.MULTILINE,
    )
    idx = 0

    def repl(m):
        nonlocal idx
        num = m.group(1)
        if not num:
            return m.group(0)
        # Do not rewrite case labels (must remain ICEs)
        prefix = src_text[: m.start()].rstrip(" \t\r\n")
        if re.search(r"(?:^|[^A-Za-z0-9_])case$", prefix):
            return m.group(0)

        low = num.lower()
        is_hex = low.startswith("0x")
        is_bin = low.startswith("0b")
        is_flt = (not is_hex and not is_bin) and ("." in num or "e" in low)

        if is_hex:
            clean = re.sub(r"[uUlL]+$", "", num)
            digits = clean[2:].lstrip("0")
            if len(digits) <= 16:
                return m.group(0)
            is_u = "u" in num.lower() or len(digits) >= 16
            vname = f"__udt_num_{idx}"
            idx += 1
            big_lits[vname] = ("int", clean, True if is_u else False)
            decls.append(f"static const unsigned long long {vname} = 0ULL;")
            return vname

        if is_bin:
            clean = re.sub(r"[uUlL]+$", "", num)
            bits = clean[2:].lstrip("0")
            if len(bits) <= 64:
                return m.group(0)
            vname = f"__udt_num_{idx}"
            idx += 1
            big_lits[vname] = ("int", clean, True)
            decls.append(f"static const unsigned long long {vname} = 0ULL;")
            return vname

        if is_flt:
            clean = re.sub(r"[fFlL]+$", "", num)
            has_exp = "e" in clean.lower()
            big_exp = False
            if has_exp:
                try:
                    exp_part = int(re.split(r"[eE]", clean, maxsplit=1)[1])
                    big_exp = abs(exp_part) >= 15
                except ValueError:
                    big_exp = True
            sig_digits = re.split(r"[eE]", clean, maxsplit=1)[0].replace(".", "").lstrip("0")
            if not big_exp and len(sig_digits) < 15:
                return m.group(0)
            vname = f"__udt_num_{idx}"
            idx += 1
            big_lits[vname] = ("flt", clean, False)
            decls.append(f"static const long double {vname} = 0.0L;")
            return vname

        clean = re.sub(r"[uUlL]+$", "", num)
        if len(clean.lstrip("0")) < 19:
            return m.group(0)
        is_u = "u" in num[len(clean):].lower()
        vname = f"__udt_num_{idx}"
        idx += 1
        big_lits[vname] = ("int", clean, is_u)
        decls.append(f"static const unsigned long long {vname} = 0ULL;")
        return vname

    body = tok_re.sub(repl, src_text)
    if not decls:
        return src_text, big_lits
    return "\n".join(decls) + "\n" + body, big_lits


def main():
    if len(sys.argv) < 3:
        print("Usage: udt_translate.py <input.c> <output.c> [clang_flags...]", file=sys.stderr)
        sys.exit(1)
    in_c = sys.argv[1]
    out_c = sys.argv[2]
    extra_flags = sys.argv[3:]
    raw_src = open(in_c, "r", encoding="utf-8").read()
    pre_src, big_lits = _preprocess_big_literals(raw_src)
    ast_target = in_c
    tmp_path = None
    if big_lits:
        import tempfile
        fd, tmp_path = tempfile.mkstemp(suffix=".c", prefix="udt_pre_")
        with os.fdopen(fd, "w", encoding="utf-8") as tf:
            tf.write(pre_src)
        ast_target = tmp_path
    try:
        cmd = ["clang", "-Xclang", "-ast-dump=json", "-fsyntax-only", "-std=gnu11"] + extra_flags + [ast_target]
        ast_json = subprocess.check_output(cmd, text=True)
        ast = json.loads(ast_json)
        src_text = pre_src if big_lits else raw_src
        tr = Translator(ast_target, src_text, ast, big_lits=big_lits)
        translated = tr.translate()
    finally:
        if tmp_path and os.path.exists(tmp_path):
            os.remove(tmp_path)
    with open(out_c, "w", encoding="utf-8") as f:
        f.write(translated)


if __name__ == "__main__":
    main()
