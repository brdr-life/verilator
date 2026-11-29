// -*- mode: C++; c-file-style: "cc-mode" -*-
//*************************************************************************
// DESCRIPTION: Verilator: Convert forceable signals, process force/release
//
// Code available from: https://verilator.org
//
//*************************************************************************
//
// This program is free software; you can redistribute it and/or modify it
// under the terms of either the GNU Lesser General Public License Version 3
// or the Perl Artistic License Version 2.0.
// SPDX-FileCopyrightText: 2003-2026 Wilson Snyder
// SPDX-License-Identifier: LGPL-3.0-only OR Artistic-2.0
//
//*************************************************************************
//  V3Force's Transformations:
//
//  For each forceable var/net "<name>":
//    - Create <name>__VforceVec (VlForceVec) to track active force ranges
//    - Create <name>__VforceRHS<ID> vars to hold RHS shadow values
//    - Add continuous assignments: <name>__VforceRHS<ID> = RHS
//
//  For each `force <name>[range] = <RHS>` with ID:
//    - <name>__VforceVec.addForce(lsb, msb, &__VforceRHS, rhsLsb)
//
//  For each `release <name>[range]`:
//    - If not continuously driven: <name> = VlForceVec::read(<name>, __VforceVec)
//    - <name>__VforceVec.release(lsb, msb)
//
//  For each read of <name>:
//    - Replace with: VlForceVec::read(<name>, __VforceVec)
//
//  For each read of a path of an unpacked struct, or of an element or the whole of an unpacked
//  array of structs, with forced paths below it:
//    - Keep a read shadow <name>__VforcePathRd<N>: the path with the forces below it
//      written over it, set by a combinational block and updated after each force,
//      release and write of the variable
//    - Replace the read with the read shadow
//
//*************************************************************************

#include "V3PchAstNoMT.h"  // VL_MT_DISABLED_CODE_UNIT

#include "V3Force.h"

#include "V3Stats.h"
#include "V3UniqueNames.h"
#include "V3VNUserAllocator.h"

VL_DEFINE_DEBUG_FUNCTIONS;

class ForceState final {
public:
    struct ForceRange VL_NOT_FINAL {
        int m_rangeLsb = 0;  // VlForceVec range: bit index or array element index
        int m_rangeMsb = 0;  // VlForceVec range: bit index or array element index
        int m_padLsb = 0;  // Bit positions for RHS padding
        int m_padMsb = 0;  // Bit positions for RHS padding
    };

    struct ForceInfo final : ForceRange {
        // MEMBERS
        int m_forceId = 0;  // Unique (per signal) variable of this force assignment
        bool m_hasArraySel = false;  // If this has an array select on LHS
        bool m_isExternal = false;  // Synthetic force for the public force controls
        bool m_skipRdRefresh = false;  // finalizeRhsVars's force-rd-update block refreshes forceRd
        AstVarScope* m_rhsVarVscp = nullptr;  // Scope of the var containing RHSID
        AstNodeExpr* m_rhsExprp = nullptr;  // Expression on RHS of this force assignment

        ForceInfo() = default;
        ForceInfo(int rangeLsb, int rangeMsb, int padLsb, int padMsb, int forceId,
                  bool hasArraySel, AstVarScope* rhsVarVscp, AstNodeExpr* rhsExprp)
            : m_forceId{forceId}
            , m_hasArraySel{hasArraySel}
            , m_rhsVarVscp{rhsVarVscp}
            , m_rhsExprp{rhsExprp} {
            m_rangeLsb = rangeLsb;
            m_rangeMsb = rangeMsb;
            m_padLsb = padLsb;
            m_padMsb = padMsb;
        }
    };

    struct ForcedPath final {
        int m_index = 0;  // Index of the path, 0 for the whole variable or element
        // Copy of the target of a force of the path by element of an unpacked array variable,
        // else 0, deleted by ~ForceState.  Empty if the path is only released
        std::map<int, AstNodeExpr*> m_elemps;
    };

    struct PathRd final {
        AstVarScope* m_vscp = nullptr;  // The read shadow
        size_t m_depth = 0;  // Selects of the path read
        AstNodeStmt* m_updatep = nullptr;  // Statements updating all of the shadow
        AstVarScope* m_loopVscp = nullptr;  // Element index of loops updating the shadow
    };

    struct PathWrite final {
        AstNodeStmt* m_stmtp = nullptr;  // Statement changing the variable
        AstNodeExpr* m_pathp = nullptr;  // Path it writes, see writtenPath()
        AstNodeExpr* m_belowp = nullptr;  // Path above its first non-constant index
        string m_key;  // Key of 'm_belowp'
        int m_elem = -1;  // Element of the path
        AstNodeStmt* m_lastp = nullptr;  // Last statement of its run of forces and releases
    };

    struct VarForceInfo final {
        AstVarScope* m_forceVecVscp = nullptr;  // Scope of the __VforceVec (VlForceVec) variable
        AstVarScope* m_forceRdVscp = nullptr;  // Scope of the __VforceRd (read-back) variable
        AstVarScope* m_forceEnVscp = nullptr;  // Scope of the __VforceEn (force enable) variable
        AstVarScope* m_forceValVscp = nullptr;  // Scope of the __VforceVal (force value) variable
        AstVarScope* m_varVscp = nullptr;  // Scope of the forced (original) variable
        AstVar* m_varp = nullptr;  // The forced (original) variable
        AstScope* m_scopep = nullptr;  // Scope containing the forced variable
        std::unordered_map<AstAssignForce*, ForceInfo> m_forces;
        int m_elems = 1;  // Elements of an unpacked array variable
        int m_nextForcePathIndex = 1;  // Start at 1 so 0 can be the base path (whole signal)
        // Each path forced or released by path, by key.  Sorted, so a path precedes the paths
        // below it
        std::map<string, ForcedPath> m_forcedPaths;
        // Keys of the paths above the forced paths with an array select, up to the variable,
        // which has the empty key.  Derived from m_forcedPaths, so a read is checked with one
        // lookup instead of a scan of the paths below it
        std::unordered_set<string> m_aboveForcedArrays;
        // Set while replacing reads of a variable with forced paths below the read
        std::map<std::pair<int, string>, PathRd> m_pathRds;  // Per element and path read
        std::vector<AstNodeStmt*> m_writeStmtps;  // Statements to update shadows after
        // Path a force or release statement of those changes, as a write of it would
        std::unordered_map<const AstNodeStmt*, AstNodeExpr*> m_stmtPathps;
        // Copy of each released path no force targets, deleted by ~ForceState
        std::unordered_map<int, AstNodeExpr*> m_releasedExprps;

        // Return false if a selector cannot be on a forced path, with its type in 'out'.  Only a
        // read may have one, such as of a queue or an associative array, and nothing below it
        // can be forced.
        static bool buildForcePathKeyRecurse(AstNodeExpr* nodep, string& out) {
            if (VN_IS(nodep, VarRef)) return true;
            if (const AstSel* const selp = VN_CAST(nodep, Sel)) {
                // A part-select is a bit range of the path it selects from
                return buildForcePathKeyRecurse(selp->fromp(), out);
            }
            if (AstStructSel* const selp = VN_CAST(nodep, StructSel)) {
                AstNodeExpr* const fromp = selp->fromp();
                if (!buildForcePathKeyRecurse(fromp, out)) return false;
                // Members of an unpacked union are overlaid
                out += (VN_IS(fromp->dtypep()->skipRefp(), UnionDType) ? "|U" : "|T")
                       + selp->name();
                return true;
            }
            if (const AstArraySel* const selp = VN_CAST(nodep, ArraySel)) {
                if (!buildForcePathKeyRecurse(selp->fromp(), out)) return false;
                // The key is relative to the element of an unpacked array variable
                if (out.empty()) return true;
                // Only a read may have a non-constant index, which matches no forced path
                const AstConst* const constp = VN_CAST(selp->bitp(), Const);
                out += "|A" + (constp ? cvtToStr(constp->toSInt()) : "?");
                return true;
            }
            out = nodep->prettyTypeNameQ();
            return false;
        }

        static string forcePathKey(AstNodeExpr* nodep) {
            string out;
            UASSERT_OBJ(buildForcePathKeyRecurse(nodep, out), nodep,
                        "Unsupported: opaque force path selector " << out);
            return out;
        }

        // Returns 0 for a whole element of an unpacked array variable
        int getOrCreateForcePathIndex(AstNodeExpr* nodep) {
            const string key = forcePathKey(nodep);
            if (key.empty()) return 0;
            const auto pair = m_forcedPaths.emplace(key, ForcedPath{m_nextForcePathIndex});
            if (pair.second) ++m_nextForcePathIndex;
            return pair.first->second.m_index;
        }

        void addForcedPath(AstNodeExpr* nodep, int index) {
            // The path of a forced part-select, as it is a bit range of the path
            while (AstSel* const selp = VN_CAST(nodep, Sel)) nodep = selp->fromp();
            const string key = forcePathKey(nodep);
            ForcedPath& pathr = m_forcedPaths[key];
            pathr.m_index = index / m_elems;
            AstNodeExpr*& exprpr = pathr.m_elemps[index % m_elems];
            if (exprpr) return;
            // A copy, as a force statement is deleted once converted
            exprpr = nodep->cloneTreePure(false);
            addAboveForcedArray(key);
        }

        // Add the paths above a forced path with an array select, up to the variable
        void addAboveForcedArray(string key) {
            if (key.find("|A") == string::npos) return;
            do {
                key.erase(key.rfind('|'));
            } while (m_aboveForcedArrays.emplace(key).second && !key.empty());
        }

        // True if a path other than the whole variable or element has an index
        bool hasPathIndex() const { return m_nextForcePathIndex > 1; }

        // True if a force targets the path of the key, in any element
        bool isForcedKey(const string& key) const {
            const auto it = m_forcedPaths.find(key);
            return it != m_forcedPaths.end() && !it->second.m_elemps.empty();
        }

        // Index of the path if a force targets it in any element, else -1
        int forcedPathIndex(AstNodeExpr* nodep) const {
            string key;
            if (!buildForcePathKeyRecurse(nodep, key)) return -1;
            // The whole variable or element, but not an array of elements
            if (key.empty() && isUnpackedArrayDType(nodep->dtypep())) return -1;
            const auto it = m_forcedPaths.find(key);
            return it != m_forcedPaths.end() && !it->second.m_elemps.empty() ? it->second.m_index
                                                                             : -1;
        }

        // Element of an unpacked array variable the path is in, -1 if not one constant element
        int pathElem(AstNodeExpr* nodep) const {
            if (forcePathKey(nodep).empty() && isUnpackedArrayDType(nodep->dtypep())) return -1;
            const ArraySelInfo info = getArraySelInfo(nodep);
            std::vector<int> indices;
            for (const AstArraySel* const selp : info.m_sels) {
                const AstConst* const constp = VN_CAST(selp->bitp(), Const);
                if (!constp) return -1;
                indices.push_back(constp->toSInt());
            }
            return flattenIndex(indices, arraySelDimSizes(info));
        }

        // Force targets below the path, in its element if constant, with their indices, each
        // before those below it.  With 'overlaid' also in other members of unions on the path.
        std::vector<std::pair<AstNodeExpr*, int>> forcedPathsBelow(AstNodeExpr* nodep,
                                                                   bool overlaid) const {
            const string key = forcePathKey(nodep);
            const int elem = pathElem(nodep);
            // The path is the first 'size' characters of the key, or is below that
            const auto within = [&key](const string& path, size_t size) {
                return path.size() >= size && !path.compare(0, size, key, 0, size)
                       && (path.size() == size || path[size] == '|');
            };
            std::vector<std::pair<AstNodeExpr*, int>> result;
            const auto add = [&](const ForcedPath& path) {
                if (elem >= 0) {
                    const auto eit = path.m_elemps.find(elem);
                    if (eit != path.m_elemps.end()) {
                        result.emplace_back(eit->second, path.m_index * m_elems + elem);
                    }
                    return;
                }
                for (const auto& eit : path.m_elemps) {
                    result.emplace_back(eit.second, path.m_index * m_elems + eit.first);
                }
            };
            // Elements are below an array of them
            if (key.empty() && isUnpackedArrayDType(nodep->dtypep())) {
                const auto it = m_forcedPaths.find("");
                if (it != m_forcedPaths.end()) add(it->second);
            }
            // The paths below are together in the sorted map, as are those below the outermost
            // union on the path, which holds the overlaid members
            const size_t unionPos = overlaid ? key.find("|U") : string::npos;
            const size_t scopeSize = unionPos == string::npos ? key.size() : unionPos;
            for (auto it = m_forcedPaths.lower_bound(key.substr(0, scopeSize) + "|");
                 it != m_forcedPaths.end() && within(it->first, scopeSize); ++it) {
                const string& path = it->first;
                bool match = path.size() > key.size() && within(path, key.size());
                for (size_t pos = unionPos; !match && pos != string::npos;
                     pos = key.find("|U", pos + 1)) {
                    const size_t memberSize = std::min(key.find('|', pos + 1), key.size());
                    match = path.size() > pos && within(path, pos) && !within(path, memberSize);
                }
                if (match) add(it->second);
            }
            return result;
        }

        // True if a force or release target has an array select below a variable forced by
        // path, and a selector that cannot be on a forced path, such as of a class member
        static bool isUnsupportedPath(AstNodeExpr* lhsp) {
            const AstVar* const varp = getOneVarRef(lhsp)->varp();
            string key;
            return !isBitwiseDType(varp) && !isUnpackedArrayDType(varp->dtypep())
                   && !getArraySelInfo(lhsp).empty() && !buildForcePathKeyRecurse(lhsp, key);
        }

        // The path of the force or release at the index of a VlForceVec, kept for the pass
        AstNodeExpr* stmtPath(AstNodeExpr* pathp, int index) {
            const auto it = m_forcedPaths.find(forcePathKey(pathp));
            if (it != m_forcedPaths.end()) {
                const auto eit = it->second.m_elemps.find(index % m_elems);
                if (eit != it->second.m_elemps.end()) return eit->second;
            }
            AstNodeExpr*& exprpr = m_releasedExprps[index];
            if (!exprpr) exprpr = pathp->cloneTreePure(false);
            return exprpr;
        }

        // True if a forced path with an array select is below the path
        bool isAboveForcedArray(AstNodeExpr* nodep) const {
            string key;
            return buildForcePathKeyRecurse(nodep, key) && m_aboveForcedArrays.count(key);
        }

        // True if a forced path with an array select is an element of the array or below one,
        // or is the array or above it, so a non-constant index into it may select a forced
        // value.  Paths forced without an array select are not considered
        bool isForcedArray(AstNodeExpr* arrayp) const {
            string key;
            if (!buildForcePathKeyRecurse(arrayp, key)) return false;
            if (m_aboveForcedArrays.count(key)) return true;
            for (; key.find("|A") != string::npos; key.erase(key.rfind('|'))) {
                if (isForcedKey(key)) return true;
            }
            return false;
        }
    };

    struct ForceHelperVars final {
        AstVar* m_rdVarp = nullptr;  // The __VforceRd (read-back) variable
        AstVar* m_enVarp = nullptr;  // The __VforceEn (force enable) variable
        AstVar* m_valVarp = nullptr;  // The __VforceVal (force value) variable
    };

    struct ArraySelInfo final {
        std::vector<AstArraySel*> m_sels;  // Array selects of the element, outer first
        std::vector<AstArraySel*> m_memberSels;  // Array selects below a struct member
        bool m_hasBitSel = false;  // Bit-select was found along the path too
        bool empty() const { return m_sels.empty() && m_memberSels.empty(); }  // No array select
    };

    struct ForceRangeInfo final : ForceRange {
        bool m_hasArraySel = false;  // LHS has an array select
        ArraySelInfo m_arrayInfo;  // Array-select information collected for the LHS
    };

private:
    using ScopeVarCache = std::unordered_map<const AstVar*, AstVarScope*>;

    // NODE STATE
    //  AstVarRef::user1      -> bool.  Not to replace reference
    //  AstAssignForce::user2 -> bool.  Force is synthetic (externally forceable)
    //  AstVar::user3         -> ForceHelperVars via m_forceHelperVarsByVar
    const VNUser1InUse m_user1InUse;
    const VNUser2InUse m_user2InUse;

public:
    using ForceHelperVarsByVar = VNUser3Allocator<AstVar, ForceHelperVars>;
    // Raw-variable reads never to replace, even in the other pass (see markPermanentlyProtected)
    using ProtectedVarRefSet = std::unordered_set<const AstVarRef*>;
    // AstVarScopes with force-rd-update logic already generated, by either pass
    using BuiltVarScopeSet = std::unordered_set<const AstVarScope*>;

private:
    ForceHelperVarsByVar& m_forceHelperVarsByVar;
    std::vector<VarForceInfo> m_varInfos;  // Indexed by stable variable ID
    std::unordered_map<AstVarScope*, int> m_varToId;
    std::unordered_set<AstVar*> m_clockedWrites;
    std::unordered_map<AstVar*, std::vector<ForceInfo*>> m_rhsDepToForces;
    std::unordered_map<AstScope*, ScopeVarCache> m_scopeVarCaches;
    bool m_doingAssign = false;  // If true, we're processing procedural continuous assign
                                 // statements instead of force statements
    ProtectedVarRefSet& m_permanentlyProtected;
    BuiltVarScopeSet& m_forceRdUpdateBuilt;

public:
    ForceState(bool doingAssign, ForceHelperVarsByVar& forceHelperVarsByVar,
               ProtectedVarRefSet& permanentlyProtected, BuiltVarScopeSet& forceRdUpdateBuilt)
        : m_forceHelperVarsByVar{forceHelperVarsByVar}
        , m_doingAssign{doingAssign}
        , m_permanentlyProtected{permanentlyProtected}
        , m_forceRdUpdateBuilt{forceRdUpdateBuilt} {}
    ~ForceState() {
        for (const VarForceInfo& info : m_varInfos) {
            for (const auto& it : info.m_forcedPaths) {
                for (const auto& eit : it.second.m_elemps) eit.second->deleteTree();
            }
            for (const auto& it : info.m_releasedExprps) it.second->deleteTree();
        }
    }
    VL_UNCOPYABLE(ForceState);

    // STATIC METHODS
    static AstConst* makeZeroConst(AstNode* nodep, int width) {
        V3Number zero{nodep, width};
        zero.setAllBits0();
        return new AstConst{nodep->fileline(), zero};
    }

    static AstConst* makeConst32(FileLine* flp, int value) {
        return new AstConst{flp, AstConst::WidthedValue{}, 32, static_cast<uint32_t>(value)};
    }

    static AstConst* makeRangeMaskConst(AstNode* nodep, int width, int lsb, int msb) {
        V3Number mask{nodep, width};
        mask.setAllBits0();
        for (int bit = lsb; bit <= msb; ++bit) mask.setBit(bit, 1);
        return new AstConst{nodep->fileline(), mask};
    }

    static AstNodeExpr* zeroPadToBaseWidth(AstNodeExpr* exprp, int baseWidth, int padLsb,
                                           int padMsb) {
        if (baseWidth <= 0) return exprp;
        const int lowPad = padLsb;
        const int highPad = baseWidth - (padMsb + 1);
        if (lowPad > 0) {
            exprp = new AstConcat{exprp->fileline(), exprp, makeZeroConst(exprp, lowPad)};
        }
        if (highPad > 0) {
            exprp = new AstConcat{exprp->fileline(), makeZeroConst(exprp, highPad), exprp};
        }
        return exprp;
    }

    static bool isUnpackedArrayDType(const AstNodeDType* dtypep) {
        return VN_IS(dtypep->skipRefp(), UnpackArrayDType);
    }

    static bool isBitwiseDType(const AstNode* nodep) {
        const AstBasicDType* const basicp = nodep->dtypep()->skipRefp()->basicp();
        return basicp && !basicp->isDouble() && !basicp->isString() && !basicp->isOpaque();
    }

    static AstNodeExpr* castToNodeDType(AstNodeExpr* exprp, AstNode* dtypeFromp) {
        const AstNodeDType* const dtypep = dtypeFromp->dtypep()->skipRefp();
        const AstBasicDType* const basicp = dtypep->basicp();
        if (!basicp || basicp->isDouble() || basicp->isString() || basicp->isOpaque()
            || dtypep->isWide() || isUnpackedArrayDType(dtypep)) {
            return exprp;
        }
        return new AstCCast{exprp->fileline(), exprp, dtypeFromp};
    }

    static void markNonReplaceable(AstVarRef* const nodep) { nodep->user1SetOnce(); }
    bool isNotReplaceable(const AstVarRef* const nodep) const {
        return nodep->user1() || m_permanentlyProtected.count(nodep) > 0;
    }
    // Like markNonReplaceable(), but persists into the other of the force/assign pass too
    void markPermanentlyProtected(AstVarRef* const nodep) const {
        markNonReplaceable(nodep);
        m_permanentlyProtected.insert(nodep);
    }

    static std::vector<ForceInfo*> forceInfosInIdOrder(VarForceInfo& info) {
        std::vector<ForceInfo*> forceps;
        forceps.reserve(info.m_forces.size());
        for (auto& it : info.m_forces) forceps.push_back(&it.second);
        std::sort(forceps.begin(), forceps.end(), [](const ForceInfo* ap, const ForceInfo* bp) {
            return ap->m_forceId < bp->m_forceId;
        });
        return forceps;
    }

    static std::vector<const ForceInfo*> forceInfosInIdOrder(const VarForceInfo& info) {
        std::vector<const ForceInfo*> forceps;
        forceps.reserve(info.m_forces.size());
        for (const auto& it : info.m_forces) forceps.push_back(&it.second);
        std::sort(forceps.begin(), forceps.end(), [](const ForceInfo* ap, const ForceInfo* bp) {
            return ap->m_forceId < bp->m_forceId;
        });
        return forceps;
    }

    // Forces of an unpacked struct or union variable are tracked by path
    static bool isUnpackedStruct(const AstVar* varp) {
        return !isBitwiseDType(varp) && VN_IS(varp->dtypeSkipRefp(), NodeUOrStructDType);
    }
    // Forces of the variable are tracked by path: an unpacked struct or union, or an unpacked
    // array of them once a path below an element is forced
    static bool hasPaths(const VarForceInfo& info) {
        return isUnpackedStruct(info.m_varp)
               || (isUnpackedArrayDType(info.m_varp->dtypep()) && info.hasPathIndex());
    }

    static AstNodeExpr* pathFromp(AstNodeExpr* nodep) {
        if (AstStructSel* const selp = VN_CAST(nodep, StructSel)) return selp->fromp();
        if (AstNodeSel* const selp = VN_CAST(nodep, NodeSel)) return selp->fromp();
        return nullptr;
    }

    // Of the array selects only ArraySel: elements of dynamically sized arrays cannot be
    // forced, only the whole array
    static bool isOpaquePathSelector(const AstNode* nodep) {
        return VN_IS(nodep, Sel) || VN_IS(nodep, ArraySel) || VN_IS(nodep, StructSel);
    }

    // The expression an opaque path selector selects from
    static AstNodeExpr* selectorFromp(AstNode* nodep) {
        if (AstSel* const selp = VN_CAST(nodep, Sel)) return selp->fromp();
        if (AstArraySel* const selp = VN_CAST(nodep, ArraySel)) return selp->fromp();
        return VN_AS(nodep, StructSel)->fromp();
    }

    static bool isOutermostOpaquePathSelector(const AstNode* nodep) {
        if (!isOpaquePathSelector(nodep)) return false;
        // Not the 'fromp' of a selector; 'backp' may also be the previous node in a list
        AstNode* const backp = nodep->backp();
        return !backp || !isOpaquePathSelector(backp) || selectorFromp(backp) != nodep;
    }

    static AstVarRef* getOneVarRef(AstNodeExpr* forceStmtp) {
        AstNode* const basep = forceStmtp->baseFromp(true);
        if (AstSampled* sampledp = VN_CAST(basep, Sampled))
            if (AstNodeExpr* exprp = VN_CAST(sampledp->exprp(), NodeExpr))
                return getOneVarRef(exprp);
        AstVarRef* const varRefp = VN_CAST(basep, VarRef);
        UASSERT_OBJ(varRefp, forceStmtp, "Force/release expression has no VarRef at its base");
        return varRefp;
    }

    static AstNodeExpr* buildNestedArraySel(FileLine* flp, AstNodeExpr* fromp,
                                            const std::vector<int>& indicies) {
        AstNodeExpr* curp = fromp;
        for (const int idx : indicies) curp = new AstArraySel{flp, curp, idx};
        return curp;
    }

    template <typename Fn>
    static AstNodeStmt* foreachUnpackedLeaf(const std::vector<AstUnpackArrayDType*>& dims,
                                            Fn buildLeaf) {
        AstNodeStmt* headp = nullptr;
        AstNodeStmt* tailp = nullptr;
        if (dims.empty()) return nullptr;
        int total = 1;
        for (const AstUnpackArrayDType* const dp : dims) total *= dp->elementsConst();
        if (total <= 0) return nullptr;
        std::vector<int> idx(dims.size(), 0);
        for (int flat = 0; flat < total; ++flat) {
            AstNodeStmt* const stmtp = buildLeaf(idx, flat);
            if (!headp) {
                headp = stmtp;
            } else {
                tailp->addNext(stmtp);
            }
            tailp = stmtp;
            for (int d = static_cast<int>(dims.size()) - 1; d >= 0; --d) {
                if (++idx[d] < dims[d]->elementsConst()) break;
                idx[d] = 0;
            }
        }
        return headp;
    }

    ForceRangeInfo getForceRangeInfo(AstNodeExpr* lhsp, AstVar* varp,
                                     bool requireConstRangeSelect) {
        ForceRangeInfo info;
        info.m_arrayInfo = getArraySelInfo(lhsp);
        // V3Width rejects a non-constant index of a force or release, not of a procedural assign
        for (const std::vector<AstArraySel*>* const selsp :
             {&info.m_arrayInfo.m_sels, &info.m_arrayInfo.m_memberSels}) {
            for (const AstArraySel* const selp : *selsp) {
                UASSERT_OBJ(VN_IS(selp->bitp(), Const), selp,
                            "Unsupported: force on non-constant array select");
            }
        }
        // An array select below a struct variable is instead part of an opaque path
        info.m_hasArraySel
            = !info.m_arrayInfo.m_sels.empty() && isUnpackedArrayDType(varp->dtypep());

        info.m_padMsb = isBitwiseDType(varp) ? (varp->width() - 1) : 0;

        if (const AstSel* const outerSelp = VN_CAST(lhsp, Sel)) {
            int totalLsb = 0;
            for (AstNodeExpr* curp = lhsp; const AstSel* const selp = VN_CAST(curp, Sel);
                 curp = selp->fromp()) {
                if (requireConstRangeSelect) {
                    UASSERT_OBJ(VN_IS(selp->lsbp(), Const), lhsp,
                                "Unsupported: force on non-const range select");
                }
                totalLsb += selp->lsbConst();
            }
            info.m_padLsb = totalLsb;
            info.m_padMsb = totalLsb + outerSelp->widthConst() - 1;
        }

        info.m_rangeLsb = info.m_padLsb;
        info.m_rangeMsb = info.m_padMsb;
        if (info.m_hasArraySel) {
            // Unpacked array selections are tracked as a single flattened element index
            // inside VlForceVec, regardless of how many unpacked dimensions the source uses.
            std::vector<int> indices;
            indices.reserve(info.m_arrayInfo.m_sels.size());
            for (AstArraySel* const selp : info.m_arrayInfo.m_sels) {
                indices.push_back(VN_AS(selp->bitp(), Const)->toSInt());
            }
            info.m_rangeLsb = flattenIndex(indices, arraySelDimSizes(info.m_arrayInfo));

            info.m_rangeMsb = info.m_rangeLsb;
        } else if (isUnpackedArrayDType(varp->dtypep())) {
            lhsp->v3fatalSrc("Whole unpacked-array force/release should have been lowered via "
                             "element selections");
        }
        if (!isBitwiseDType(varp) && !VN_IS(lhsp, VarRef)) {
            // Non-bitwise member/struct paths cannot use a real bit range, so map each distinct
            // source path onto a synthetic index in VlForceVec and use that index consistently
            // for force, release, and readback.  Path 'index' of element 'elem' of an array of
            // 'elems' is at 'index * elems + elem', above the whole elements (path 0).
            VarForceInfo& varInfo = getOrCreateVarInfo(getOneVarRef(lhsp)->varScopep());
            const int index = varInfo.getOrCreateForcePathIndex(lhsp);
            const int64_t elems = elemCount(info.m_arrayInfo);
            // A path with an array select is forced in the VlForceVec only, not in __VforceVal
            if (varp->isForceable() && info.m_arrayInfo.empty()) {
                lhsp->v3warn(E_UNSUPPORTED, "Unsupported: force or release of a member of a "
                                            "forceable unpacked struct");
            } else if (elems * (index + 1) > std::numeric_limits<int>::max()) {
                lhsp->v3warn(E_UNSUPPORTED, "Unsupported: force or release of a member of an "
                                            "element of a too large unpacked array");
            } else {
                varInfo.m_elems = static_cast<int>(elems);
                info.m_rangeLsb = index * elems + (info.m_hasArraySel ? info.m_rangeLsb : 0);
                info.m_rangeMsb = info.m_rangeLsb;
            }
        }
        return info;
    }

    AstNodeExpr* addRhsValueReads(const VarForceInfo& varInfo, AstNodeExpr* exprp) const {
        if (!doingAssign()) return exprp;

        const std::vector<const ForceInfo*> forceps = forceInfosInIdOrder(varInfo);
        if (forceps.empty()) return exprp;

        // VlForceVec stores pointers to RHS shadows, so expose those reads to scheduling.
        AstCExpr* const cexprp = new AstCExpr{exprp->fileline(), AstCExpr::Pure{}};
        cexprp->dtypeFrom(exprp);
        cexprp->add("(");
        for (const ForceInfo* const finfop : forceps) {
            UASSERT_OBJ(finfop->m_rhsVarVscp, exprp, "No RHS var for forced variable");
            AstVarRef* const refp
                = new AstVarRef{exprp->fileline(), finfop->m_rhsVarVscp, VAccess::READ};
            markNonReplaceable(refp);
            cexprp->add("(void)(");
            cexprp->add(refp);
            cexprp->add("), ");
        }
        cexprp->add(exprp);
        cexprp->add(")");
        return cexprp;
    }

    AstNodeExpr* createForceReadCall(const VarForceInfo& varInfo, FileLine* flp, VCMethod method,
                                     AstNodeExpr* originalExprp, AstNode* dtypeFromp,
                                     AstNodeExpr* indexExprp) const {
        UASSERT(varInfo.m_forceVecVscp, "No forceVec for forced variable");

        // Protect only the read this call replaces, which would otherwise be replaced
        // again and recurse.  Everything else in the expression is an ordinary read and
        // must still see its own force, including an index read of the same array as in
        // 'mem[mem[0]]'.
        markNonReplaceable(getOneVarRef(originalExprp));
        AstNodeExpr* const origValp
            = addRhsValueReads(varInfo, castToNodeDType(originalExprp, dtypeFromp));

        AstCMethodHard* const callp = new AstCMethodHard{
            flp, new AstVarRef{flp, varInfo.m_forceVecVscp, VAccess::READ}, method, origValp};
        if (indexExprp) callp->addPinsp(indexExprp);
        callp->dtypeFrom(dtypeFromp);
        return callp;
    }

    AstNodeExpr* createForceRdExpression(const VarForceInfo& varInfo, FileLine* flp) const {
        UASSERT(varInfo.m_varVscp, "No base var scope for forced variable");
        AstVar* const varp = varInfo.m_varVscp->varp();
        if (VN_IS(varp->dtypeSkipRefp(), UnpackArrayDType)) {
            // Array element forces live in the force vector, including partial-element forces.
            // The assign pass reuses the force-read shadow, as for an array element read.
            if (doingAssign()) { return new AstVarRef{flp, varInfo.m_forceRdVscp, VAccess::READ}; }
            // Whole-array force reads introduce artificial scheduling cycles.
            varp->fileline()->modifyWarnOff(V3ErrorCode::UNOPTFLAT, true);
            AstVarRef* const baseRefp = new AstVarRef{flp, varInfo.m_varVscp, VAccess::READ};
            markPermanentlyProtected(baseRefp);
            return createForceReadCall(varInfo, flp, VCMethod::FORCE_READ, baseRefp, varp,
                                       nullptr);
        }
        AstVarRef* const baseRefp = new AstVarRef{flp, varInfo.m_varVscp, VAccess::READ};
        markPermanentlyProtected(baseRefp);
        AstNodeExpr* const enRefp = new AstVarRef{flp, varInfo.m_forceEnVscp, VAccess::READ};
        AstNodeExpr* const valRefp = new AstVarRef{flp, varInfo.m_forceValVscp, VAccess::READ};
        if (isBitwiseDType(varp)) {
            return new AstOr{
                flp, new AstAnd{flp, enRefp, valRefp},
                new AstAnd{flp, new AstNot{flp, enRefp->cloneTreePure(false)}, baseRefp}};
        }
        return new AstCond{flp, enRefp, valRefp, baseRefp};
    }

    AstNodeStmt* createForceRdUpdateStmt(const VarForceInfo& varInfo) const {
        UASSERT(varInfo.m_forceRdVscp, "No forceRd for forced variable");
        AstVar* const varp = varInfo.m_varVscp->varp();
        if (VN_IS(varp->dtypeSkipRefp(), UnpackArrayDType)) {
            return createForceRdUpdateStmtUnpacked(varInfo);
        }
        FileLine* const flp = varInfo.m_varVscp->fileline();
        return new AstAssign{flp, new AstVarRef{flp, varInfo.m_forceRdVscp, VAccess::WRITE},
                             createForceRdExpression(varInfo, flp)};
    }

    AstNodeStmt* createForceRdUpdateStmtUnpacked(const VarForceInfo& varInfo) const {
        FileLine* const flp = varInfo.m_varVscp->fileline();
        AstVar* const varp = varInfo.m_varVscp->varp();
        AstUnpackArrayDType* const arrDtypep = VN_AS(varp->dtypep()->skipRefp(), UnpackArrayDType);
        const std::vector<AstUnpackArrayDType*> dims = arrDtypep->unpackDimensions();
        AstNodeStmt* const stmtsp = foreachUnpackedLeaf(
            dims, [&](const std::vector<int>& idx, int /*flat*/) -> AstNodeStmt* {
                AstVarRef* const baseRefp = new AstVarRef{flp, varInfo.m_varVscp, VAccess::READ};
                markPermanentlyProtected(baseRefp);
                AstNodeExpr* const baseSelp = buildNestedArraySel(flp, baseRefp, idx);
                AstNodeExpr* const enSelp = buildNestedArraySel(
                    flp, new AstVarRef{flp, varInfo.m_forceEnVscp, VAccess::READ}, idx);
                AstNodeExpr* const valSelp = buildNestedArraySel(
                    flp, new AstVarRef{flp, varInfo.m_forceValVscp, VAccess::READ}, idx);
                AstNodeExpr* const readExprp = new AstOr{
                    flp, new AstAnd{flp, enSelp, valSelp},
                    new AstAnd{flp, new AstNot{flp, enSelp->cloneTreePure(false)}, baseSelp}};
                AstNodeExpr* const rdLhsSelp = buildNestedArraySel(
                    flp, new AstVarRef{flp, varInfo.m_forceRdVscp, VAccess::WRITE}, idx);
                return new AstAssign{flp, rdLhsSelp, readExprp};
            });
        // Whole-array reads use the force vector, whose external-force entries point to
        // RHS shadows. Refresh those alongside forceRd so blocking writes are visible
        // before the next statement. Only synthetic expressions are safe to reevaluate here.
        for (const ForceInfo* const finfop : forceInfosInIdOrder(varInfo)) {
            if (!finfop->m_isExternal) continue;
            stmtsp->addNext(new AstAssign{flp,
                                          new AstVarRef{flp, finfop->m_rhsVarVscp, VAccess::WRITE},
                                          finfop->m_rhsExprp->cloneTreePure(false)});
        }
        return stmtsp;
    }

    VarForceInfo& getOrCreateVarInfo(AstVarScope* vscp) {
        const auto it = m_varToId.find(vscp);
        if (it != m_varToId.end()) return m_varInfos[it->second];

        m_varToId.emplace(vscp, m_varInfos.size());
        m_varInfos.emplace_back();
        VarForceInfo& info = m_varInfos.back();
        info.m_varVscp = vscp;
        info.m_varp = vscp->varp();
        info.m_scopep = vscp->scopep();

        AstVar* const varp = info.m_varp;
        if (!varp->isForceable()) return info;

        FileLine* const flp = varp->fileline();
        ForceHelperVars& helperVars = m_forceHelperVarsByVar(varp);
        const bool helperVarsBuilt = helperVars.m_rdVarp != nullptr;
        UASSERT_OBJ(helperVarsBuilt == (helperVars.m_enVarp != nullptr)
                        && helperVarsBuilt == (helperVars.m_valVarp != nullptr),
                    varp, "Incomplete force helper set");
        if (!helperVarsBuilt) {
            const bool unpacked = isUnpackedArrayDType(varp->dtypep());
            const VVarType enValType = unpacked ? VVarType::WIRE : VVarType::VAR;
            AstNodeDType* const enDtypep
                = unpacked || isBitwiseDType(varp) ? varp->dtypep() : varp->findBitDType();
            helperVars.m_rdVarp
                = new AstVar{flp, VVarType::WIRE, varp->name() + "__VforceRd", varp->dtypep()};
            helperVars.m_rdVarp->sigPublic(true);
            varp->forceRdVarp(helperVars.m_rdVarp);
            helperVars.m_enVarp
                = new AstVar{flp, enValType, varp->name() + "__VforceEn", enDtypep};
            helperVars.m_enVarp->sigUserRWPublic(true);
            varp->forceEnVarp(helperVars.m_enVarp);
            helperVars.m_valVarp
                = new AstVar{flp, enValType, varp->name() + "__VforceVal", varp->dtypep()};
            helperVars.m_valVarp->sigUserRWPublic(true);
            varp->forceValVarp(helperVars.m_valVarp);
            varp->addNextHere(helperVars.m_rdVarp);
            varp->addNextHere(helperVars.m_enVarp);
            varp->addNextHere(helperVars.m_valVarp);
        }

        info.m_forceRdVscp = findScopeVar(info.m_scopep, helperVars.m_rdVarp);
        info.m_forceEnVscp = findScopeVar(info.m_scopep, helperVars.m_enVarp);
        info.m_forceValVscp = findScopeVar(info.m_scopep, helperVars.m_valVarp);
        if (info.m_forceRdVscp || info.m_forceEnVscp || info.m_forceValVscp) {
            UASSERT_OBJ(info.m_forceRdVscp && info.m_forceEnVscp && info.m_forceValVscp, vscp,
                        "Incomplete pre-existing force helper set");
        } else {
            info.m_forceRdVscp = new AstVarScope{flp, info.m_scopep, helperVars.m_rdVarp};
            info.m_forceEnVscp = new AstVarScope{flp, info.m_scopep, helperVars.m_enVarp};
            info.m_forceValVscp = new AstVarScope{flp, info.m_scopep, helperVars.m_valVarp};
            info.m_scopep->addVarsp(info.m_forceRdVscp);
            info.m_scopep->addVarsp(info.m_forceEnVscp);
            info.m_scopep->addVarsp(info.m_forceValVscp);
        }
        return info;
    }

    void markClockedWrite(AstVar* varp) { m_clockedWrites.insert(varp); }
    bool hasClockedWrite(AstVar* varp) const { return m_clockedWrites.count(varp); }

    bool doingAssign() const { return m_doingAssign; }

    const VarForceInfo* getVarInfo(AstVarScope* vscp) const {
        const auto it = m_varToId.find(vscp);
        return it != m_varToId.end() ? &m_varInfos[it->second] : nullptr;
    }
    VarForceInfo* getVarInfo(AstVarScope* vscp) {
        return const_cast<VarForceInfo*>(static_cast<const ForceState*>(this)->getVarInfo(vscp));
    }

    AstVarScope* findScopeVar(AstScope* scopep, const AstVar* varp) {
        ScopeVarCache& cache = m_scopeVarCaches[scopep];
        if (cache.empty()) {
            for (AstVarScope* const vscp : scopep->varspList()) {
                cache.emplace(vscp->varp(), vscp);
            }
        }
        const auto it = cache.find(varp);
        return it != cache.end() ? it->second : nullptr;
    }
    void addForceAssignment(AstVar* varp, AstVarScope* vscp, AstNodeExpr* rhsExprp,
                            AstAssignForce* forceStmtp, int rangeLsb, int rangeMsb, int padLsb,
                            int padMsb, bool hasArraySel, bool skipRdRefresh = false) {
        v3Global.setUsesForce();
        varp->setForcedByCode();

        VarForceInfo& info = getOrCreateVarInfo(vscp);
        const int forceId = info.m_forces.size();
        FileLine* const flp = varp->fileline();
        AstScope* const scopep = vscp->scopep();
        // Allocate one force vector per variable, no matter how many individual force
        // statements later target slices/elements of that variable.
        if (!info.m_forceVecVscp) {
            AstCDType* const forceVecDtypep = new AstCDType{flp, "VlForceVec"};
            v3Global.rootp()->typeTablep()->addTypesp(forceVecDtypep);

            AstVar* const forceVecVarp
                = new AstVar{flp, VVarType::MEMBER,
                             varp->name() + (m_doingAssign ? "_VassignVec" : "__VforceVec") + "__"
                                 + scopep->nameDotless(),
                             forceVecDtypep};
            forceVecVarp->funcLocal(false);
            forceVecVarp->isInternal(true);
            varp->addNextHere(forceVecVarp);
            info.m_forceVecVscp = new AstVarScope{flp, scopep, forceVecVarp};
            scopep->addVarsp(info.m_forceVecVscp);
        }

        auto pair = info.m_forces.emplace(forceStmtp,
                                          ForceInfo{rangeLsb, rangeMsb, padLsb, padMsb, forceId,
                                                    hasArraySel, nullptr, rhsExprp});
        ForceInfo& finfo = pair.first->second;
        finfo.m_isExternal = forceStmtp->user2();
        finfo.m_skipRdRefresh = skipRdRefresh;
        // A non-bitwise variable is forced by path
        if (!isBitwiseDType(varp)) info.addForcedPath(forceStmtp->lhsp(), rangeLsb);
        if (doingAssign()) {
            std::vector<AstVar*> depVarps;
            finfo.m_rhsExprp->foreach([&](AstVarRef* const refp) {
                if (!refp->access().isReadOnly()) return;
                AstVar* const depVarp = refp->varp();
                if (depVarp
                    && std::find(depVarps.begin(), depVarps.end(), depVarp) == depVarps.end()) {
                    depVarps.push_back(depVarp);
                }
            });
            for (AstVar* const depVarp : depVarps) m_rhsDepToForces[depVarp].push_back(&finfo);
        }

        UINFO(3, "Added force ID " << forceId << " for " << varp->name() << " [" << rangeMsb << ":"
                                   << rangeLsb << "]\n");
    }

    static void collectArraySelInfo(AstNodeExpr* exprp, ArraySelInfo& info) {
        if (const auto* const selp = VN_CAST(exprp, Sel)) {
            info.m_hasBitSel = true;
            collectArraySelInfo(selp->fromp(), info);
        } else if (auto* const selp = VN_CAST(exprp, ArraySel)) {
            collectArraySelInfo(selp->fromp(), info);
            const bool elem = info.m_memberSels.empty() && !VN_IS(selp->fromp(), StructSel);
            (elem ? info.m_sels : info.m_memberSels).push_back(selp);
        } else if (const auto* const memberp = VN_CAST(exprp, StructSel)) {
            collectArraySelInfo(memberp->fromp(), info);
        }
    }

    // The first union from the variable that the path selects a member of, or nullptr
    static AstNodeExpr* firstUnionp(AstNodeExpr* exprp) {
        if (const AstSel* const selp = VN_CAST(exprp, Sel)) return firstUnionp(selp->fromp());
        if (const AstArraySel* const selp = VN_CAST(exprp, ArraySel)) {
            return firstUnionp(selp->fromp());
        }
        if (const AstStructSel* const selp = VN_CAST(exprp, StructSel)) {
            if (AstNodeExpr* const unionp = firstUnionp(selp->fromp())) return unionp;
            if (VN_IS(selp->fromp()->dtypep()->skipRefp(), UnionDType)) return selp->fromp();
        }
        return nullptr;
    }

    static ArraySelInfo getArraySelInfo(AstNodeExpr* exprp) {
        ArraySelInfo info;
        collectArraySelInfo(exprp, info);
        return info;
    }

    static std::vector<int> arraySelDimSizes(const ArraySelInfo& info) {
        std::vector<int> dims;
        dims.reserve(info.m_sels.size());
        for (AstArraySel* const selp : info.m_sels) {
            AstNodeDType* const dtypep = selp->fromp()->dtypep()->skipRefp();
            const AstUnpackArrayDType* const arrayp = VN_CAST(dtypep, UnpackArrayDType);
            UASSERT_OBJ(arrayp, selp, "Array select is not on unpacked array");
            dims.push_back(arrayp->declRange().elements());
        }
        return dims;
    }

    static int flattenIndex(const std::vector<int>& indices, const std::vector<int>& dimSizes) {
        UASSERT(indices.size() == dimSizes.size(), "Array index and dimension size mismatch");
        int index = 0;
        int stride = 1;
        for (int i = static_cast<int>(indices.size()) - 1; i >= 0; --i) {
            index += indices[i] * stride;
            stride *= dimSizes[i];
        }
        return index;
    }

    static AstNodeExpr* buildFlattenIndexExpr(FileLine* flp, const ArraySelInfo& info) {
        const std::vector<int> dimSizes = arraySelDimSizes(info);
        bool allConst = true;
        for (AstArraySel* const selp : info.m_sels) {
            if (!VN_IS(selp->bitp(), Const)) {
                allConst = false;
                break;
            }
        }
        if (allConst) {
            std::vector<int> constIndices;
            constIndices.reserve(info.m_sels.size());
            for (AstArraySel* const selp : info.m_sels) {
                constIndices.push_back(VN_AS(selp->bitp(), Const)->toSInt());
            }
            return makeConst32(flp, flattenIndex(constIndices, dimSizes));
        }
        // A read may select the element at run time, so compute the same flattened index
        // as flattenIndex() does, but as an expression.  Only a force target has to be a
        // constant element; 'array[i]' with a variable 'i' is an ordinary read.
        AstNodeExpr* resultp = nullptr;
        int stride = 1;
        for (int i = static_cast<int>(info.m_sels.size()) - 1; i >= 0; --i) {
            AstNodeExpr* termp = info.m_sels[i]->bitp()->cloneTreePure(false);
            // V3Width sizes an array index to at most 32 bits, so widening is all that
            // is needed to keep the arithmetic below width matched.
            if (termp->width() < 32) termp = new AstExtend{flp, termp, 32};
            if (stride != 1) termp = new AstMul{flp, termp, makeConst32(flp, stride)};
            resultp = resultp ? new AstAdd{flp, resultp, termp} : termp;
            stride *= dimSizes[i];
        }
        return resultp;
    }

    static int64_t elemCount(const ArraySelInfo& info) {
        int64_t elems = 1;
        for (const int size : arraySelDimSizes(info)) elems *= size;
        return elems;
    }

    // Index of path 'index' (0 for the whole element) of the selected element, see
    // getForceRangeInfo().  Without element selects this is 'index'.
    static AstNodeExpr* buildPathIndexExpr(FileLine* flp, const ArraySelInfo& info, int index) {
        const int elems = static_cast<int>(elemCount(info));
        AstNodeExpr* const elemp = buildFlattenIndexExpr(flp, info);
        if (const AstConst* const constp = VN_CAST(elemp, Const)) {
            const int elem = constp->toSInt();
            VL_DO_DANGLING(elemp->deleteTree(), elemp);
            return makeConst32(flp, index * elems + elem);
        }
        // An out of range element must not read the force of another path
        return new AstCond{
            flp, new AstLt{flp, elemp, makeConst32(flp, elems)},
            new AstAdd{flp, elemp->cloneTreePure(false), makeConst32(flp, index * elems)},
            makeConst32(flp, -1)};
    }

    static AstNodeExpr* buildRhsDataExpr(FileLine* flp, const ForceInfo& finfo) {
        UASSERT(finfo.m_rhsVarVscp, "RHS var scope not assigned");
        return new AstVarRef{flp, finfo.m_rhsVarVscp, VAccess::READ};
    }

    void finalizeRhsVars() {
        for (VarForceInfo& info : m_varInfos) {
            AstVar* const varp = info.m_varp;
            if (info.m_forces.empty()) continue;

            AstScope* const scopep = info.m_scopep;
            UASSERT_OBJ(scopep, varp, "Missing scope for force RHS vars");

            FileLine* const flp = varp->fileline();
            const std::vector<ForceInfo*> forceps = forceInfosInIdOrder(info);

            for (ForceInfo* const finfop : forceps) {
                ForceInfo& finfo = *finfop;
                UASSERT_OBJ(finfo.m_rhsExprp, varp, "Missing RHS expression for ForceInfo");

                // Create per-force temporary storage for the captured RHS value.
                AstVar* const rhsVarp = new AstVar{
                    flp, VVarType::VAR,
                    varp->name() + (doingAssign() ? "_VassignRHS" : "__VforceRHS")
                        + std::to_string(finfo.m_forceId) + "__" + scopep->nameDotless(),
                    finfo.m_rhsExprp->dtypep()};
                rhsVarp->noSubst(true);
                rhsVarp->sigPublic(true);
                rhsVarp->setForcedByCode();
                varp->addNextHere(rhsVarp);
                finfo.m_rhsVarVscp = new AstVarScope{flp, scopep, rhsVarp};
                scopep->addVarsp(finfo.m_rhsVarVscp);

                // Array reads use the force vector even when a public read shadow exists.
                // Keep their consumers ordered after RHS capture through forceVec.touch().
                // always_comb begin
                //   forceRHS[id] = rhsExpr;
                //   forceVec.touch();  // When reads use the force vector
                // end
                AstAssign* const rhsAssignp = new AstAssign{
                    flp, new AstVarRef{flp, finfo.m_rhsVarVscp, VAccess::WRITE}, finfo.m_rhsExprp};

                if (!info.m_forceRdVscp || isUnpackedArrayDType(varp->dtypep())) {
                    // touch() is intentionally a semantic no-op at runtime: it creates an
                    // explicit use/ordering edge from the RHS-capture logic to the force vector
                    // so later optimization/scheduling passes keep this update path connected.
                    AstCMethodHard* const touchCallp = new AstCMethodHard{
                        flp, new AstVarRef{flp, info.m_forceVecVscp, VAccess::WRITE},
                        VCMethod::FORCE_TOUCH};
                    touchCallp->dtypeSetVoid();
                    AstNodeStmt* const touchStmtp = touchCallp->makeStmt();
                    rhsAssignp->addNextHere(touchStmtp);
                }

                // Run both updates in a combinational always block.
                AstAlways* const alwaysp
                    = new AstAlways{flp, VAlwaysKwd::ALWAYS, nullptr, rhsAssignp};
                AstSenTree* const senTreep
                    = new AstSenTree{flp, new AstSenItem{flp, AstSenItem::Combo{}}};
                AstActive* const activep = new AstActive{flp, "force-rhs-update", senTreep};
                activep->senTreeStorep(activep->sentreep());
                activep->addProcsp(alwaysp);
                scopep->addBlocksp(activep);
            }

            if (info.m_forceRdVscp) {
                if (!m_forceRdUpdateBuilt.insert(info.m_varVscp).second) continue;
                AstActive* const activeInitp = new AstActive{
                    flp, "force-init",
                    new AstSenTree{flp, new AstSenItem{flp, AstSenItem::Static{}}}};
                activeInitp->senTreeStorep(activeInitp->sentreep());
                AstNodeStmt* initStmtp = nullptr;
                if (AstUnpackArrayDType* const arrDtypep
                    = VN_CAST(varp->dtypeSkipRefp(), UnpackArrayDType)) {
                    const std::vector<AstUnpackArrayDType*> dims = arrDtypep->unpackDimensions();
                    const int innerWidth = dims.back()->subDTypep()->skipRefp()->width();
                    initStmtp = foreachUnpackedLeaf(
                        dims, [&](const std::vector<int>& idx, int /*flat*/) -> AstNodeStmt* {
                            AstNodeExpr* const lhsp = buildNestedArraySel(
                                flp, new AstVarRef{flp, info.m_forceEnVscp, VAccess::WRITE}, idx);
                            return new AstAssign{flp, lhsp, makeZeroConst(varp, innerWidth)};
                        });
                } else {
                    initStmtp = new AstAssign{
                        flp, new AstVarRef{flp, info.m_forceEnVscp, VAccess::WRITE},
                        makeZeroConst(varp, info.m_forceEnVscp->width())};
                }
                initStmtp->addNext(createForceRdUpdateStmt(info));
                activeInitp->addProcsp(new AstInitial{flp, initStmtp});
                scopep->addBlocksp(activeInitp);

                AstSenItem* itemsp = nullptr;
                auto addSenItem = [&](AstVarScope* vscp) {
                    if (!vscp) return;
                    AstSenItem* const nextp = new AstSenItem{
                        flp, VEdgeType::ET_CHANGED, new AstVarRef{flp, vscp, VAccess::READ}};
                    if (itemsp) {
                        itemsp->addNext(nextp);
                    } else {
                        itemsp = nextp;
                    }
                };
                addSenItem(info.m_forceEnVscp);
                addSenItem(info.m_forceValVscp);
                AstVarRef* const origSenRefp = new AstVarRef{flp, info.m_varVscp, VAccess::READ};
                markPermanentlyProtected(origSenRefp);
                AstSenItem* const origItemp
                    = new AstSenItem{flp, VEdgeType::ET_CHANGED, origSenRefp};
                if (!itemsp) varp->v3fatalSrc("force-rd-update missing force-enable sen item");
                itemsp->addNext(origItemp);
                for (ForceInfo* const finfop : forceps) {
                    if (!finfop->m_isExternal) addSenItem(finfop->m_rhsVarVscp);
                }

                AstActive* const activep
                    = new AstActive{flp, "force-rd-update", new AstSenTree{flp, itemsp}};
                activep->senTreeStorep(activep->sentreep());
                activep->addProcsp(new AstAlways{flp, VAlwaysKwd::ALWAYS, nullptr,
                                                 createForceRdUpdateStmt(info)});
                scopep->addBlocksp(activep);
            }
        }
    }

    AstNode* createRhsUpdatesForWrite(FileLine* flp, AstVar* writtenVarp) const {
        if (!doingAssign()) return nullptr;

        const auto it = m_rhsDepToForces.find(writtenVarp);
        if (it == m_rhsDepToForces.end()) return nullptr;

        AstNode* headp = nullptr;
        AstNode* tailp = nullptr;
        for (const ForceInfo* const finfop : it->second) {
            UASSERT_OBJ(finfop->m_rhsVarVscp, writtenVarp, "No RHS var for forced variable");
            UASSERT_OBJ(finfop->m_rhsExprp, writtenVarp, "Missing RHS expression");
            AstAssign* const updatep
                = new AstAssign{flp, new AstVarRef{flp, finfop->m_rhsVarVscp, VAccess::WRITE},
                                finfop->m_rhsExprp->cloneTreePure(false)};
            if (tailp) {
                tailp->addNextHere(updatep);
            } else {
                headp = updatep;
            }
            tailp = updatep;
        }
        return headp;
    }

    const ForceInfo& getForceInfo(AstAssignForce* forceStmtp) const {
        AstVarScope* const vscp = getOneVarRef(forceStmtp->lhsp())->varScopep();
        const VarForceInfo* const varInfop = getVarInfo(vscp);
        UASSERT(varInfop, "Force info not found for variable");
        auto it2 = varInfop->m_forces.find(forceStmtp);
        UASSERT(it2 != varInfop->m_forces.end(), "Force statement not found");
        return it2->second;
    }

    static bool selOverlapsAnyForce(const VarForceInfo& varInfo, int selLsb, int selMsb) {
        for (const auto& pair : varInfo.m_forces) {
            if (pair.second.m_rangeLsb <= selMsb && pair.second.m_rangeMsb >= selLsb) return true;
        }
        return false;
    }

    AstNodeExpr* createForceReadExpression(const VarForceInfo& varInfo,
                                           AstVarRef* originalRefp) const {
        FileLine* const flp = originalRefp->fileline();
        AstVarRef* const refp = originalRefp->cloneTreePure(false);
        refp->access(VAccess::READ);
        return createForceReadCall(varInfo, flp, VCMethod::FORCE_READ, refp, refp->varp(),
                                   nullptr);
    }

    // Build a selected force read. Takes ownership of the prepared value and index.
    AstNodeExpr* createForceReadSelExpression(const VarForceInfo& varInfo, AstNodeExpr* valuep,
                                              AstNodeExpr* lsbp, AstNodeExpr* selPathp) const {
        FileLine* const flp = selPathp->fileline();
        AstCMethodHard* const callp = new AstCMethodHard{
            flp, new AstVarRef{flp, varInfo.m_forceVecVscp, VAccess::READ},
            VCMethod::FORCE_READ_SEL, makeConst32(flp, varInfo.m_varp->width())};
        callp->addPinsp(valuep);
        callp->addPinsp(lsbp);
        callp->addPinsp(makeConst32(flp, selPathp->width()));
        callp->dtypeFrom(selPathp);
        return callp;
    }

    AstNodeExpr* createForceReadIndexExpression(const VarForceInfo& varInfo,
                                                AstNodeExpr* originalExprp,
                                                AstNodeExpr* indexExprp) const {
        FileLine* const flp = originalExprp->fileline();
        AstNodeExpr* const exprp = originalExprp->cloneTreePure(false);
        // Must be an LValue to a static variable
        VN_AS(exprp->getVAccessTargetRecurse(), VarRef)->access(VAccess::READ);
        return createForceReadCall(varInfo, flp, VCMethod::FORCE_READ_INDEX, exprp, originalExprp,
                                   indexExprp);
    }

    // forceVec.release(lsb, msb)
    static AstCMethodHard* newReleaseCall(const VarForceInfo& varInfo, FileLine* flp, int lsb,
                                          int msb) {
        AstCMethodHard* const callp
            = new AstCMethodHard{flp, new AstVarRef{flp, varInfo.m_forceVecVscp, VAccess::WRITE},
                                 VCMethod::FORCE_RELEASE, makeConst32(flp, lsb)};
        callp->addPinsp(makeConst32(flp, msb));
        callp->dtypeSetVoid();
        return callp;
    }

    // Read 'valuep', or the value forced at the index.  Takes ownership of both.
    AstNodeExpr* createForcePathIndexRead(const VarForceInfo& varInfo, AstNodeExpr* valuep,
                                          AstNodeExpr* indexp) const {
        FileLine* const flp = valuep->fileline();
        // An aggregate is forced whole or not at all, so is read by reference
        const bool aggregate = !isBitwiseDType(valuep) || isUnpackedArrayDType(valuep->dtypep());
        AstNodeDType* const dtypep = valuep->dtypep();
        AstCMethodHard* const callp = new AstCMethodHard{
            flp, new AstVarRef{flp, varInfo.m_forceVecVscp, VAccess::READ},
            aggregate ? VCMethod::FORCE_READ_INDEX_REF : VCMethod::FORCE_READ_INDEX,
            addRhsValueReads(varInfo, castToNodeDType(valuep, valuep))};
        callp->addPinsp(indexp);
        callp->dtypep(dtypep);
        return callp;
    }

    // Read a path of a variable through the forces of the path and of the paths it is below,
    // outermost first.  Returns nullptr if there is no such force.
    AstNodeExpr* createForcePathChain(const VarForceInfo& varInfo, AstNodeExpr* exprp) const {
        while (AstSel* const selp = VN_CAST(exprp, Sel)) exprp = selp->fromp();
        FileLine* const flp = exprp->fileline();
        AstNodeExpr* topp = exprp->cloneTreePure(false);
        const ArraySelInfo elemInfo = getArraySelInfo(topp);
        std::vector<AstNodeExpr*> chain;  // From the path in to the variable
        for (AstNodeExpr* nodep = topp; nodep; nodep = pathFromp(nodep)) chain.push_back(nodep);
        AstVarRef* const refp = VN_AS(chain.back(), VarRef);
        refp->access(VAccess::READ);
        markNonReplaceable(refp);
        std::vector<int> indices;  // Looked up before the path is edited
        for (AstNodeExpr* const nodep : chain) indices.push_back(varInfo.forcedPathIndex(nodep));
        bool forced = false;
        for (size_t i = chain.size(); i--;) {
            if (indices[i] < 0) continue;
            forced = true;
            AstNodeExpr* const indexp = buildPathIndexExpr(flp, elemInfo, indices[i]);
            if (i == 0) {
                topp = createForcePathIndexRead(varInfo, topp, indexp);
            } else {
                VNRelinker relinker;
                chain[i]->unlinkFrBack(&relinker);
                relinker.relink(createForcePathIndexRead(varInfo, chain[i], indexp));
            }
        }
        if (!forced) VL_DO_CLEAR(topp->deleteTree(), topp = nullptr);
        return topp;
    }

    // Read a path of a variable.  Returns nullptr if no force changes it.
    AstNodeExpr* createForcePathRead(VarForceInfo& varInfo, AstNodeExpr* exprp) {
        const auto belows = varInfo.forcedPathsBelow(exprp, false);
        if (belows.empty()) return createForcePathChain(varInfo, exprp);
        const int elem = varInfo.pathElem(exprp);
        if (elem < 0 && !VN_IS(exprp, VarRef)) {
            // Not in one constant element, so select from the read of the whole array
            AstNodeExpr* const newp = exprp->cloneTreePure(false);
            AstVarRef* const refp = getOneVarRef(newp);
            refp->replaceWith(createForcePathRead(varInfo, refp));
            VL_DO_DANGLING(refp->deleteTree(), refp);
            return newp;
        }
        // Forces of paths below are written over a copy, which is kept up to date in a
        // variable as a read may be where no statement can be added
        FileLine* const flp = exprp->fileline();
        PathRd& rd = varInfo.m_pathRds[{elem, VarForceInfo::forcePathKey(exprp)}];
        if (rd.m_vscp) return new AstVarRef{flp, rd.m_vscp, VAccess::READ};
        AstScope* const scopep = varInfo.m_scopep;
        AstVar* const rdVarp = new AstVar{
            flp, VVarType::MODULETEMP,
            varInfo.m_varp->name() + (m_doingAssign ? "__VassignPathRd" : "__VforcePathRd")
                + cvtToStr(varInfo.m_pathRds.size()) + "__" + scopep->nameDotless(),
            exprp->dtypep()};
        varInfo.m_varp->addNextHere(rdVarp);
        rd.m_vscp = new AstVarScope{flp, scopep, rdVarp};
        scopep->addVarsp(rd.m_vscp);
        for (AstNodeExpr* nodep = exprp; (nodep = pathFromp(nodep));) ++rd.m_depth;
        rd.m_updatep = createForcePathRdUpdate(varInfo, rd, exprp, exprp);
        AstActive* const activep = new AstActive{
            flp, "force-rd-update", new AstSenTree{flp, new AstSenItem{flp, AstSenItem::Combo{}}}};
        activep->senTreeStorep(activep->sentreep());
        activep->addProcsp(new AstAlways{flp, VAlwaysKwd::ALWAYS, nullptr, rd.m_updatep});
        scopep->addBlocksp(activep);
        return new AstVarRef{flp, rd.m_vscp, VAccess::READ};
    }

    // The same path as 'pathp', but in the read shadow, and with 'loop' in the element of the
    // loop index of the shadow
    static AstNodeExpr* pathInShadow(const VarForceInfo& varInfo, const PathRd& rd,
                                     AstNodeExpr* pathp, VAccess access, bool loop) {
        FileLine* const flp = rd.m_vscp->fileline();
        AstNodeExpr* const newp = pathp->cloneTreePure(false);
        std::vector<AstNodeExpr*> chain;
        for (AstNodeExpr* nodep = newp; nodep; nodep = pathFromp(nodep)) chain.push_back(nodep);
        if (loop) {
            const std::vector<int> sizes = arraySelDimSizes(getArraySelInfo(pathp));
            int stride = varInfo.m_elems;
            for (size_t dim = 0; dim < sizes.size(); ++dim) {
                // As flattenIndex() the last dimension varies fastest
                stride /= sizes[dim];
                AstNodeExpr* indexp = new AstVarRef{flp, rd.m_loopVscp, VAccess::READ};
                if (stride != 1) indexp = new AstDiv{flp, indexp, makeConst32(flp, stride)};
                if (dim) indexp = new AstModDiv{flp, indexp, makeConst32(flp, sizes[dim])};
                AstNodeExpr* const bitp = VN_AS(chain[chain.size() - 2 - dim], ArraySel)->bitp();
                bitp->replaceWith(indexp);
                VL_DO_DANGLING(bitp->deleteTree(), bitp);
            }
        }
        AstNodeExpr* const oldp = chain[chain.size() - 1 - rd.m_depth];
        AstNodeExpr* const refp = new AstVarRef{flp, rd.m_vscp, access};
        if (oldp != newp) oldp->replaceWith(refp);
        VL_DO_DANGLING(oldp->deleteTree(), oldp);
        return chain.size() == rd.m_depth + 1 ? refp : newp;
    }

    // Update a read shadow at 'pathp', then write the forces of paths below 'belowp' over it,
    // other than those at the 'released' indices
    AstNodeStmt* createForcePathRdUpdate(const VarForceInfo& varInfo, PathRd& rd,
                                         AstNodeExpr* pathp, AstNodeExpr* belowp,
                                         const std::unordered_set<int>& released = {}) const {
        FileLine* const flp = rd.m_vscp->fileline();
        const auto elemRef
            = [&](VAccess access) { return new AstVarRef{flp, rd.m_loopVscp, access}; };
        AstNodeExpr* valuep = createForcePathChain(varInfo, pathp);
        if (!valuep) {
            valuep = pathp->cloneTreePure(false);
            getOneVarRef(valuep)->access(VAccess::READ);
            markNonReplaceable(getOneVarRef(valuep));
        }
        AstNodeStmt* const stmtsp
            = new AstAssign{flp, pathInShadow(varInfo, rd, pathp, VAccess::WRITE, false), valuep};
        std::vector<std::pair<AstNodeExpr*, int>> belows;
        for (const auto& below : varInfo.forcedPathsBelow(belowp, false)) {
            if (!released.count(below.second)) belows.push_back(below);
        }
        for (size_t i = 0, j; i < belows.size(); i = j) {
            AstNodeExpr* const exprp = belows[i].first;
            const int index = belows[i].second;
            // The same path in equally spaced elements is updated by a loop, as V3Reorder
            // is quadratic in the statements of a block
            const auto samePath = [&](size_t other) {
                return other < belows.size()
                       && belows[other].second / varInfo.m_elems == index / varInfo.m_elems;
            };
            const int step = samePath(i + 1) ? belows[i + 1].second - index : 0;
            for (j = i + 1; samePath(j) && belows[j].second - belows[j - 1].second == step;) ++j;
            // Other than for consecutive elements of a one dimensional array the loop is
            // slower than the statements, so is only used for many elements
            static constexpr size_t MIN_FAST_LOOP_ELEMS = 2;
            static constexpr size_t MIN_LOOP_ELEMS = 16;
            const bool fast = step == 1 && getArraySelInfo(exprp).m_sels.size() == 1;
            if (j - i < (fast ? MIN_FAST_LOOP_ELEMS : MIN_LOOP_ELEMS)) {
                j = i + 1;
                stmtsp->addNext(new AstAssign{
                    flp, pathInShadow(varInfo, rd, exprp, VAccess::WRITE, false),
                    createForcePathIndexRead(
                        varInfo, pathInShadow(varInfo, rd, exprp, VAccess::READ, false),
                        makeConst32(flp, index))});
                continue;
            }
            if (!rd.m_loopVscp) {
                AstVar* const varp
                    = new AstVar{flp, VVarType::MODULETEMP, rd.m_vscp->varp()->name() + "__Velem",
                                 rd.m_vscp->findUInt32DType()};
                rd.m_vscp->varp()->addNextHere(varp);
                rd.m_loopVscp = new AstVarScope{flp, rd.m_vscp->scopep(), varp};
                rd.m_vscp->scopep()->addVarsp(rd.m_loopVscp);
            }
            const int elem = index % varInfo.m_elems;
            const int endElem = belows[j - 1].second % varInfo.m_elems + 1;
            AstLoop* const loopp = new AstLoop{flp};
            loopp->addStmtsp(new AstLoopTest{
                flp, loopp, new AstLt{flp, elemRef(VAccess::READ), makeConst32(flp, endElem)}});
            loopp->addStmtsp(new AstAssign{
                flp, pathInShadow(varInfo, rd, exprp, VAccess::WRITE, true),
                createForcePathIndexRead(
                    varInfo, pathInShadow(varInfo, rd, exprp, VAccess::READ, true),
                    new AstAdd{flp, makeConst32(flp, index - elem), elemRef(VAccess::READ)})});
            loopp->addStmtsp(
                new AstAssign{flp, elemRef(VAccess::WRITE),
                              new AstAdd{flp, elemRef(VAccess::READ), makeConst32(flp, step)}});
            stmtsp->addNext(new AstAssign{flp, elemRef(VAccess::WRITE), makeConst32(flp, elem)});
            stmtsp->addNext(loopp);
        }
        return stmtsp;
    }

    // Release the forces of paths below the path of a variable, with
    // 'overlaid' see forcedPathsBelow().  With 'keep' the variable first takes their values.
    AstNodeStmt* createReleaseBelow(const VarForceInfo& varInfo, AstNodeExpr* exprp, bool overlaid,
                                    bool keep) const {
        FileLine* const flp = exprp->fileline();
        // The forces of overlaid members are released whole, not only the bits a part-select
        // overlays
        if (overlaid && VN_IS(exprp, Sel)
            && varInfo.forcedPathsBelow(exprp, true).size()
                   != varInfo.forcedPathsBelow(exprp, false).size()) {
            exprp->v3warn(E_UNSUPPORTED, "Unsupported: force or release of a part-select of an "
                                         "unpacked union member that a forced member overlays: "
                                             << varInfo.m_varp->prettyNameQ());
        }
        AstNodeStmt* keepsp = nullptr;
        AstNodeStmt* releasesp = nullptr;
        std::vector<int> indices;
        for (const auto& below : varInfo.forcedPathsBelow(exprp, overlaid)) {
            if (keep) {
                AstNodeExpr* const lhsp = below.first->cloneTreePure(false);
                // The read shadow update after the release covers this write
                if (!varInfo.m_forceRdVscp) markNonReplaceable(getOneVarRef(lhsp));
                keepsp = AstNode::addNext(
                    keepsp,
                    new AstAssign{flp, lhsp,
                                  createForceReadIndexExpression(varInfo, below.first,
                                                                 makeConst32(flp, below.second))});
            }
            indices.push_back(below.second);
        }
        // Adjacent indices are released as one range
        std::sort(indices.begin(), indices.end());
        for (size_t i = 0, j; i < indices.size(); i = j) {
            for (j = i + 1; j < indices.size() && indices[j] == indices[j - 1] + 1;) ++j;
            releasesp = AstNode::addNext(
                releasesp, newReleaseCall(varInfo, flp, indices[i], indices[j - 1])->makeStmt());
        }
        return AstNode::addNextNull(keepsp, releasesp);
    }

    // The path a statement writes if it changes no more of the variable, else nullptr.
    // Sets 'belowpr' to the path above the first index that is not constant.
    static AstNodeExpr* writtenPath(const VarForceInfo& info, AstNodeStmt* stmtp,
                                    AstNodeExpr*& belowpr) {
        AstAssign* const assignp = VN_CAST(stmtp, Assign);
        const auto it = info.m_stmtPathps.find(stmtp);
        const bool isForceStmt = it != info.m_stmtPathps.end();  // A force or release of the path
        if (!isForceStmt && (!assignp || assignp->timingControlp())) return nullptr;
        AstNodeExpr* pathp = isForceStmt ? it->second : assignp->lhsp();
        while (AstSel* const selp = VN_CAST(pathp, Sel)) pathp = selp->fromp();
        // Without a key, as through a queue or an associative array, update all shadows
        string key;
        if (!VarForceInfo::buildForcePathKeyRecurse(pathp, key)) return nullptr;
        AstNodeExpr* basep = belowpr = pathp;
        // If the statement writes the variable of a reference other than as the path
        const auto written = [&](const AstVarRef* refp) {
            return stmtp->exists([&](const AstVarRef* wrp) {
                return wrp->access().isWriteOrRW() && wrp->varScopep() == refp->varScopep()
                       && wrp != refp;
            });
        };
        for (; pathFromp(basep); basep = pathFromp(basep)) {
            const AstNodeSel* const selp = VN_CAST(basep, NodeSel);
            if (!selp || VN_IS(selp->bitp(), Const)) continue;
            // An element index is not in the keys, and is known when the forces are read
            if (!VarForceInfo::forcePathKey(basep).empty()) belowpr = selp->fromp();
            // The index is read again after the write
            if (isForceStmt || !selp->bitp()->isPure() || selp->bitp()->exists(written)
                || assignp->rhsp()->exists([](const AstNodeCCall*) { return true; })) {
                return nullptr;
            }
        }
        const AstVarRef* const refp = VN_CAST(basep, VarRef);
        if (!refp || refp->varScopep() != info.m_varVscp || written(refp)) return nullptr;
        // Not in one element
        if (key.empty() && isUnpackedArrayDType(pathp->dtypep())) return nullptr;
        // Members of a union change together, so all of the outermost union is written
        const size_t unionPos = key.find("|U");
        if (unionPos == string::npos) return pathp;
        while (VarForceInfo::forcePathKey(pathp).size() > unionPos) pathp = pathFromp(pathp);
        if (VarForceInfo::forcePathKey(belowpr).size() > unionPos) belowpr = pathp;
        return pathp;
    }

    // The last of the forces and releases of the variable that follow the statement with
    // nothing between that could read a shadow of the variable or suspend
    static AstNodeStmt* lastOfForceRun(const VarForceInfo& info,
                                       const std::unordered_set<const AstVarScope*>& rdVscps,
                                       AstNodeStmt* stmtp) {
        const auto readsShadow = [&](const AstNode* nodep) {
            if (VN_IS(nodep, NodeCCall) || VN_IS(nodep, NodeFTaskRef)) return true;
            const AstVarRef* const refp = VN_CAST(nodep, VarRef);
            return refp && rdVscps.count(refp->varScopep());
        };
        AstNodeStmt* lastp = stmtp;
        for (AstNode* nodep = stmtp->nextp(); nodep; nodep = nodep->nextp()) {
            const AstAssign* const assignp = VN_CAST(nodep, Assign);
            if (!VN_IS(nodep, StmtExpr) && (!assignp || assignp->timingControlp())) break;
            if (nodep->exists(readsShadow)) break;
            if (info.m_stmtPathps.count(VN_AS(nodep, NodeStmt))) lastp = VN_AS(nodep, NodeStmt);
        }
        return lastp;
    }

    // Call 'fn' with each read shadow of the variable that the write changes, and with whether
    // all of the shadow may change, else only the path written and the forced paths below it.
    // Only the shadows of the whole array, and of the paths above, at and below the path
    // written in its element can change, so those are looked up by element and key.
    template <typename T_Fn>
    static void forEachRdChange(VarForceInfo& info, const PathWrite& write, T_Fn fn) {
        const int elem = write.m_elem;
        if (elem < 0) {
            // Each shadow changes, so visiting every one costs no more than updating them.
            // A shadow of the whole array is of all elements.
            for (auto& it : info.m_pathRds) {
                fn(it.second, !write.m_pathp || it.first.first >= 0);
            }
            return;
        }
        const string& key = write.m_key;
        const auto ait = info.m_pathRds.find({-1, ""});
        if (ait != info.m_pathRds.end()) fn(ait->second, false);
        for (size_t pos = 0; pos < key.size(); pos = key.find('|', pos + 1)) {
            const auto it = info.m_pathRds.find({elem, key.substr(0, pos)});
            if (it != info.m_pathRds.end()) fn(it->second, false);
        }
        const auto it = info.m_pathRds.find({elem, key});
        if (it != info.m_pathRds.end()) fn(it->second, true);
        // The paths below are together in the sorted map
        const string prefix = key + "|";
        for (auto bit = info.m_pathRds.lower_bound({elem, prefix});
             bit != info.m_pathRds.end() && bit->first.first == elem
             && VString::startsWith(bit->first.second, prefix);
             ++bit) {
            fn(bit->second, true);
        }
    }

    // Update the read shadows of paths after each statement that changes the variable.
    // Returns the number of statements added.
    size_t addForcePathRdUpdates() {
        size_t count = 0;
        const auto addUpdate = [&count](AstNodeStmt* stmtp, AstNodeStmt* updatep) {
            for (AstNode* nodep = updatep; nodep; nodep = nodep->nextp()) ++count;
            stmtp->addNextHere(updatep);
        };
        // A run of forces and releases that would add many statements, and more than updating
        // all of a shadow takes, instead updates all of it once after the run
        static constexpr size_t MANY_RUN_CHANGES = 16;
        for (VarForceInfo& info : m_varInfos) {
            if (info.m_pathRds.empty()) continue;
            std::vector<PathWrite> writes;
            std::unordered_map<const AstNodeStmt*, AstNodeStmt*> lastps;
            std::unordered_set<const AstVarScope*> rdVscps;
            for (const auto& it : info.m_pathRds) rdVscps.insert(it.second.m_vscp);
            for (AstNodeStmt* const stmtp : info.m_writeStmtps) {
                AstNodeExpr* belowp = nullptr;
                AstNodeExpr* const pathp = writtenPath(info, stmtp, belowp);
                AstNodeStmt* lastp = stmtp;
                if (info.m_stmtPathps.count(stmtp) && !info.m_forceRdVscp) {
                    const auto pair = lastps.emplace(stmtp, nullptr);
                    if (pair.second) {
                        pair.first->second = lastOfForceRun(info, rdVscps, stmtp);
                        for (AstNode* nodep = stmtp; nodep != pair.first->second;) {
                            nodep = nodep->nextp();
                            lastps.emplace(VN_AS(nodep, NodeStmt), pair.first->second);
                        }
                    }
                    lastp = lastps.at(stmtp);
                }
                writes.push_back({stmtp, pathp, belowp,
                                  pathp ? VarForceInfo::forcePathKey(belowp) : "",
                                  pathp ? info.pathElem(pathp) : -1, lastp});
            }
            // Changes of each shadow by each run, and the shadows each run changes in the order
            // first changed
            std::unordered_map<const AstNodeStmt*, std::unordered_map<const PathRd*, size_t>>
                runChanges;
            std::unordered_map<const AstNodeStmt*, std::vector<PathRd*>> runRdps;
            for (const PathWrite& write : writes) {
                if (!lastps.count(write.m_stmtp)) continue;
                forEachRdChange(info, write, [&](PathRd& rd, bool) {
                    if (!runChanges[write.m_lastp][&rd]++) runRdps[write.m_lastp].push_back(&rd);
                });
            }
            for (auto& rit : runChanges) {
                for (auto& it : rit.second) {
                    size_t stmts = 0;
                    for (const AstNode* nodep = it.first->m_updatep; nodep && stmts < it.second;
                         nodep = nodep->nextp()) {
                        ++stmts;
                    }
                    if (stmts == it.second || it.second < MANY_RUN_CHANGES) it.second = 0;
                }
            }
            // If the run of the write updates all of the shadow after it instead
            const auto runUpdates = [&](const AstNodeStmt* lastp, const PathRd* rdp) {
                const auto rit = runChanges.find(lastp);
                if (rit == runChanges.end()) return false;
                const auto it = rit->second.find(rdp);
                return it != rit->second.end() && it->second;
            };
            for (const PathWrite& write : writes) {
                AstNodeStmt* const stmtp = write.m_stmtp;
                std::unordered_set<int> released;  // Forces the statement released
                const auto sit = info.m_stmtPathps.find(stmtp);
                if (write.m_pathp && sit != info.m_stmtPathps.end()) {
                    for (const auto& below : info.forcedPathsBelow(sit->second, true)) {
                        released.insert(below.second);
                    }
                }
                forEachRdChange(info, write, [&](PathRd& rd, bool whole) {
                    if (runUpdates(write.m_lastp, &rd)) return;
                    if (whole) {
                        addUpdate(stmtp, rd.m_updatep->cloneTree(true));
                    } else {
                        // Only the path written and the forced paths below it change
                        addUpdate(stmtp, createForcePathRdUpdate(info, rd, write.m_pathp,
                                                                 write.m_belowp, released));
                    }
                });
                if (stmtp != write.m_lastp) continue;
                const auto rit = runRdps.find(stmtp);
                if (rit == runRdps.end()) continue;
                for (PathRd* const rdp : rit->second) {
                    if (runUpdates(stmtp, rdp)) {
                        addUpdate(stmtp, rdp->m_updatep->cloneTree(true));
                    }
                }
            }
        }
        return count;
    }

    static AstNodeExpr* rebuildSelPath(AstNodeExpr* pathp, AstNodeExpr* baseExprp) {
        if (const AstSel* const selp = VN_CAST(pathp, Sel)) {
            AstNodeExpr* const fromp = rebuildSelPath(selp->fromp(), baseExprp);
            AstSel* const outp
                = new AstSel{selp->fileline(), fromp, selp->lsbConst(), selp->widthConst()};
            outp->dtypeFrom(selp);
            return outp;
        }
        return baseExprp;
    }
};

// Split deassign concat LHS before converting to release internals.
static void splitDeassign(AstDeassign* nodep) {
    AstConcat* const concatp = VN_CAST(nodep->lhsp(), Concat);
    if (!concatp) return;

    FileLine* const flp = nodep->fileline();
    AstDeassign* const newLp = new AstDeassign{flp, concatp->lhsp()->unlinkFrBack()};
    AstDeassign* const newRp = new AstDeassign{flp, concatp->rhsp()->unlinkFrBack()};
    AstNodeExpr* const conp = concatp->unlinkFrBack();
    nodep->replaceWith(newLp);
    newLp->addNextHere(newRp);
    VL_DO_DANGLING(nodep->deleteTree(), nodep);
    VL_DO_DANGLING(conp->deleteTree(), conp);

    splitDeassign(newLp);
    splitDeassign(newRp);
}

//######################################################################
// ForceDiscoveryVisitor - Discover force statements

class ForceDiscoveryVisitor final : public VNVisitorConst {
    ForceState& m_state;  // Force state shared across passes
    bool m_inClockedActive = false;  // Under a clocked always block

    void buildForceableUnpackedArray(AstVarScope* const nodep,
                                     AstUnpackArrayDType* const arrDtypep) {
        AstVar* const varp = nodep->varp();
        const std::vector<AstUnpackArrayDType*> dims = arrDtypep->unpackDimensions();
        UASSERT_OBJ(!dims.empty(), varp,
                    "buildForceableUnpackedArray called with non-unpacked dtype");
        const AstNodeDType* const leafDtypep = dims.back()->subDTypep()->skipRefp();
        const AstBasicDType* const innerBasicp = leafDtypep->basicp();
        if (!innerBasicp || !ForceState::isBitwiseDType(innerBasicp)) {
            varp->v3warn(E_UNSUPPORTED,
                         "Unsupported: Forcing unpacked arrays of non-bitwise inner type: "
                             << varp->name());  // (#4735)
            return;
        }

        FileLine* const flp = varp->fileline();
        const int innerWidth = leafDtypep->width();

        ForceState::VarForceInfo& info = m_state.getOrCreateVarInfo(nodep);
        AstVarScope* const enVscp = info.m_forceEnVscp;
        AstVarScope* const valVscp = info.m_forceValVscp;

        AstSenItem* const itemsp = new AstSenItem{flp, VEdgeType::ET_CHANGED,
                                                  new AstVarRef{flp, enVscp, VAccess::READ}};
        AstActive* const activep = new AstActive{flp, "force-update", new AstSenTree{flp, itemsp}};
        activep->senTreeStorep(activep->sentreep());

        AstNodeStmt* const alwaysBodyHeadp = ForceState::foreachUnpackedLeaf(
            dims, [&](const std::vector<int>& idx, int flat) -> AstNodeStmt* {
                AstVarRef* const origRefp = new AstVarRef{flp, nodep, VAccess::READ};
                ForceState::markNonReplaceable(origRefp);
                AstNodeExpr* const origSelp = ForceState::buildNestedArraySel(flp, origRefp, idx);
                AstNodeExpr* const enSelp = ForceState::buildNestedArraySel(
                    flp, new AstVarRef{flp, enVscp, VAccess::READ}, idx);
                AstNodeExpr* const valSelp = ForceState::buildNestedArraySel(
                    flp, new AstVarRef{flp, valVscp, VAccess::READ}, idx);
                AstNodeExpr* const forceExprp = new AstOr{
                    flp, new AstAnd{flp, enSelp, valSelp},
                    new AstAnd{flp, new AstNot{flp, enSelp->cloneTreePure(false)}, origSelp}};
                AstNodeExpr* const lhsSelp = ForceState::buildNestedArraySel(
                    flp, new AstVarRef{flp, nodep, VAccess::WRITE}, idx);

                AstAssignForce* const forceAssignp = new AstAssignForce{flp, lhsSelp, forceExprp};
                forceAssignp->user2(true);

                AstNodeExpr* const rhsClonep = forceExprp->cloneTreePure(false);
                rhsClonep->foreach([varp](AstVarRef* const rp) {
                    if (rp->varp() == varp) ForceState::markNonReplaceable(rp);
                });
                m_state.addForceAssignment(varp, nodep, rhsClonep, forceAssignp,
                                           /*rangeLsb=*/flat, /*rangeMsb=*/flat,
                                           /*padLsb=*/0, /*padMsb=*/innerWidth - 1,
                                           /*hasArraySel=*/true, /*skipRdRefresh=*/true);
                return forceAssignp;
            });
        activep->addProcsp(new AstAlways{flp, VAlwaysKwd::ALWAYS, nullptr, alwaysBodyHeadp});
        nodep->scopep()->addBlocksp(activep);
    }

    void visit(AstAssignForce* nodep) override {
        if (nodep->user2()) return;  // External force statements are pre-registered.
        // Reported when converted
        if (ForceState::VarForceInfo::isUnsupportedPath(nodep->lhsp())) return;
        UINFO(2, "Discovering force statement: " << nodep << "\n");

        AstVarRef* const lhsVarRefp = m_state.getOneVarRef(nodep->lhsp());
        AstVar* const forcedVarp = lhsVarRefp->varp();
        UASSERT(forcedVarp, "VarRef missing Varp");

        // Resolve force bookkeeping range/padding for the LHS shape.
        ForceState::ForceRangeInfo rangeInfo
            = m_state.getForceRangeInfo(nodep->lhsp(), forcedVarp, true);

        // Keep narrow rhs, VlForceVec blends unpacked-array bit-select forces at read time
        AstNodeExpr* const rhsExprp = nodep->rhsp()->cloneTreePure(false);

        m_state.addForceAssignment(forcedVarp, lhsVarRefp->varScopep(), rhsExprp, nodep,
                                   rangeInfo.m_rangeLsb, rangeInfo.m_rangeMsb, rangeInfo.m_padLsb,
                                   rangeInfo.m_padMsb, rangeInfo.m_hasArraySel);
    }

    void visit(AstAssign* nodep) override {
        if (m_state.doingAssign() && m_inClockedActive) {
            if (AstVarRef* const lhsp = VN_CAST(nodep->lhsp(), VarRef)) {
                m_state.markClockedWrite(lhsp->varp());
            }
        }
        iterateChildrenConst(nodep);
    }

    void visit(AstActive* nodep) override {
        VL_RESTORER(m_inClockedActive);
        m_inClockedActive = nodep->hasClocked();
        iterateChildrenConst(nodep);
    }

    void visit(AstVarScope* nodep) override {
        if (nodep->varp()->isForceable()) {
            // assignAll() runs after forceAll() and traverses the same netlist with a fresh
            // ForceState. Reuse already-created public helper vars instead of regenerating
            // duplicate __Vforce* members for every forceable signal.
            if (m_state.doingAssign()) {
                m_state.getOrCreateVarInfo(nodep);
                iterateChildrenConst(nodep);
                return;
            }

            if (AstUnpackArrayDType* const arrDtypep
                = VN_CAST(nodep->varp()->dtypeSkipRefp(), UnpackArrayDType)) {
                buildForceableUnpackedArray(nodep, arrDtypep);
                iterateChildrenConst(nodep);
                return;
            }

            const AstBasicDType* const bdtypep = nodep->varp()->basicp();
            if (bdtypep && bdtypep->keyword() == VBasicDTypeKwd::STRING) {
                nodep->varp()->v3error(
                    "Forcing strings is not permitted: " << nodep->varp()->name());
            }

            // Build the per-signal force update logic.
            AstVar* const varp = nodep->varp();
            FileLine* const flp = varp->fileline();
            ForceState::VarForceInfo& info = m_state.getOrCreateVarInfo(nodep);
            AstVarScope* const enVscp = info.m_forceEnVscp;
            AstVarScope* const valVscp = info.m_forceValVscp;

            // Build an update block triggered by force-enable changes.
            AstSenItem* const itemsp = new AstSenItem{flp, VEdgeType::ET_CHANGED,
                                                      new AstVarRef{flp, enVscp, VAccess::READ}};
            AstActive* const activep
                = new AstActive{flp, "force-update", new AstSenTree{flp, itemsp}};
            activep->senTreeStorep(activep->sentreep());

            // Build expression selecting forced value when enabled, otherwise original value.
            // forceExpr = (isBitwise) ? ((en & val) | (~en & orig)) : (en ? val : orig);
            AstVarRef* const refp = new AstVarRef{flp, nodep, VAccess::READ};
            ForceState::markNonReplaceable(refp);
            AstVarRef* const enRefp = new AstVarRef{flp, enVscp, VAccess::READ};
            AstVarRef* const valRefp = new AstVarRef{flp, valVscp, VAccess::READ};
            const AstBasicDType* const basicp = varp->dtypep()->skipRefp()->basicp();
            AstNodeExpr* const forceExprp
                = basicp && basicp->isRanged()
                      ? static_cast<AstNodeExpr*>(new AstOr{
                            flp, new AstAnd{flp, enRefp, valRefp},
                            new AstAnd{flp, new AstNot{flp, enRefp->cloneTreePure(false)}, refp}})
                      : static_cast<AstNodeExpr*>(new AstCond{flp, enRefp, valRefp, refp});
            AstAssignForce* const forceAssignp
                = new AstAssignForce{flp, new AstVarRef{flp, nodep, VAccess::WRITE}, forceExprp};
            forceAssignp->user2(true);
            activep->addProcsp(new AstAlways{flp, VAlwaysKwd::ALWAYS, nullptr, forceAssignp});
            nodep->scopep()->addBlocksp(activep);

            // Clone the RHS for tracking and preserve original var refs as non-replaceable.
            AstNodeExpr* const rhsClonep = forceExprp->cloneTreePure(false);
            rhsClonep->foreach([varp](AstVarRef* const refp) {
                if (refp->varp() == varp) ForceState::markNonReplaceable(refp);
            });

            // Compute full assignment range (including unpacked arrays) for force bookkeeping.
            const bool bitwiseVar = ForceState::isBitwiseDType(varp);
            const int padMsb = bitwiseVar ? (varp->width() - 1) : 0;
            int rangeLsb = 0;
            int rangeMsb = padMsb;
            if (ForceState::isUnpackedArrayDType(varp->dtypep())) {
                nodep->v3fatalSrc("Forceable unpacked arrays should have been rejected earlier");
            }
            m_state.addForceAssignment(varp, nodep, rhsClonep, forceAssignp, rangeLsb, rangeMsb, 0,
                                       padMsb, false);
        }
        iterateChildrenConst(nodep);
    }

    void visit(AstNode* nodep) override { iterateChildrenConst(nodep); }

public:
    explicit ForceDiscoveryVisitor(AstNetlist* nodep, ForceState& state)
        : m_state{state} {
        iterateAndNextConstNull(nodep->modulesp());
    }
};

//######################################################################
// ForceConvertVisitor - Convert force/release statements

class ForceConvertVisitor final : public VNVisitor {
    ForceState& m_state;  // Force state shared across passes
    VDouble0 m_releaseReadSels;  // Statistic tracking

    // Report and remove the statement if its target is an unsupported path
    bool removeUnsupportedPath(AstNodeStmt* nodep, AstNodeExpr* lhsp, const char* whatp) {
        if (!ForceState::VarForceInfo::isUnsupportedPath(lhsp)) return false;
        nodep->v3warn(E_UNSUPPORTED,
                      "Unsupported: " << whatp
                                      << " of a path through a selector other than a struct "
                                         "member or a fixed-size array element: "
                                      << ForceState::getOneVarRef(lhsp)->varp()->prettyNameQ());
        VL_DO_DANGLING(pushDeletep(nodep->unlinkFrBack()), nodep);
        return true;
    }

    void visit(AstAssignForce* nodep) override {
        UINFO(2, "Converting force statement: " << nodep << "\n");
        const char* const whatp
            = m_state.doingAssign() ? "procedural continuous assignment" : "force";
        if (removeUnsupportedPath(nodep, nodep->lhsp(), whatp)) return;

        AstNodeExpr* const lhsp = nodep->lhsp();
        AstVarRef* const lhsVarRefp = m_state.getOneVarRef(lhsp);
        AstVar* const forcedVarp = lhsVarRefp->varp();

        const ForceState::ForceInfo& info = m_state.getForceInfo(nodep);
        ForceState::VarForceInfo* const varInfop = m_state.getVarInfo(lhsVarRefp->varScopep());
        UASSERT_OBJ(varInfop && varInfop->m_forceVecVscp, nodep, "Force info not set up");

        FileLine* const flp = nodep->fileline();

        // Assign RHS shadow value immediately so force takes effect in the same timestep.
        UASSERT_OBJ(info.m_rhsVarVscp, nodep, "No RHS var for forced variable");
        AstAssign* const rhsAssignp
            = new AstAssign{flp, new AstVarRef{flp, info.m_rhsVarVscp, VAccess::WRITE},
                            nodep->rhsp()->cloneTreePure(false)};

        AstAssign* valAssignp = nullptr;
        AstAssign* enAssignp = nullptr;
        const bool bitwiseForcedVar = ForceState::isBitwiseDType(forcedVarp);
        // When an externally forceable signal is also forced in (System)Verilog code
        // keep the public __VforceEn/__VforceVal signals in sync with the procedural force too.
        // Don't do this for array selections; those are represented only in VlForceVec.
        if (!nodep->user2() && varInfop->m_forceEnVscp && varInfop->m_forceValVscp
            && ForceState::getArraySelInfo(lhsp).empty()) {
            AstNodeExpr* baseExprp = nodep->rhsp()->cloneTreePure(false);
            baseExprp->foreach(
                [](AstVarRef* const refp) { ForceState::markNonReplaceable(refp); });
            if (bitwiseForcedVar) {
                baseExprp = ForceState::zeroPadToBaseWidth(baseExprp, forcedVarp->width(),
                                                           info.m_padLsb, info.m_padMsb);
            }
            if (bitwiseForcedVar) {
                // forceVal = (forceVal & ~mask(range)) | (rhs_padded & mask(range));
                // forceEn  = forceEn | mask(range);
                AstConst* const maskConstp = ForceState::makeRangeMaskConst(
                    nodep, forcedVarp->width(), info.m_rangeLsb, info.m_rangeMsb);
                AstNodeExpr* const valReadp
                    = new AstVarRef{flp, varInfop->m_forceValVscp, VAccess::READ};
                AstNodeExpr* const valWritep
                    = new AstVarRef{flp, varInfop->m_forceValVscp, VAccess::WRITE};
                AstNodeExpr* const notMaskp = new AstNot{flp, maskConstp};
                AstNodeExpr* const maskedOldp = new AstAnd{flp, valReadp, notMaskp};
                AstNodeExpr* const newValp = new AstOr{flp, maskedOldp, baseExprp};
                valAssignp = new AstAssign{flp, valWritep, newValp};

                AstNodeExpr* const enReadp
                    = new AstVarRef{flp, varInfop->m_forceEnVscp, VAccess::READ};
                AstNodeExpr* const enWritep
                    = new AstVarRef{flp, varInfop->m_forceEnVscp, VAccess::WRITE};
                AstNodeExpr* const newEnp
                    = new AstOr{flp, enReadp, maskConstp->cloneTreePure(false)};
                enAssignp = new AstAssign{flp, enWritep, newEnp};
            } else {
                AstConst* const oneConstp = ForceState::makeRangeMaskConst(nodep, 1, 0, 0);
                AstNodeExpr* const rhsValp = ForceState::castToNodeDType(baseExprp, forcedVarp);
                valAssignp = new AstAssign{
                    flp, new AstVarRef{flp, varInfop->m_forceValVscp, VAccess::WRITE}, rhsValp};
                enAssignp = new AstAssign{
                    flp, new AstVarRef{flp, varInfop->m_forceEnVscp, VAccess::WRITE}, oneConstp};
            }
        }

        // Verilog pseudocode:
        //   forceVec.addForce(range_lsb, range_msb, &forceRHS[id], rhs_lsb);
        const AstSel* const selLhsp = VN_CAST(lhsp, Sel);
        const bool arrayBitSel
            = (info.m_hasArraySel || !bitwiseForcedVar) && selLhsp
              && ForceState::getArraySelInfo(lhsp).m_hasBitSel
              && ForceState::isBitwiseDType(selLhsp->fromp())
              && (info.m_padMsb - info.m_padLsb + 1) < selLhsp->fromp()->width();
        AstNodeExpr* const rhsDatap = ForceState::buildRhsDataExpr(flp, info);
        AstCExpr* const rhsAddrp = new AstCExpr{flp};
        rhsAddrp->add("&(");
        rhsAddrp->add(rhsDatap);
        rhsAddrp->add(")");
        AstCMethodHard* const addForceCallp = new AstCMethodHard{
            flp, new AstVarRef{flp, varInfop->m_forceVecVscp, VAccess::WRITE}, VCMethod::FORCE_ADD,
            ForceState::makeConst32(flp, info.m_rangeLsb)};
        addForceCallp->addPinsp(ForceState::makeConst32(flp, info.m_rangeMsb));
        addForceCallp->addPinsp(rhsAddrp);
        addForceCallp->addPinsp(
            ForceState::makeConst32(flp, arrayBitSel ? info.m_padLsb : info.m_rangeLsb));
        if (arrayBitSel) {
            addForceCallp->addPinsp(ForceState::makeConst32(flp, info.m_padLsb));
            addForceCallp->addPinsp(ForceState::makeConst32(flp, info.m_padMsb));
            addForceCallp->addPinsp(ForceState::makeConst32(flp, selLhsp->fromp()->width()));
        }
        addForceCallp->dtypeSetVoid();
        AstNodeStmt* const stmtp = addForceCallp->makeStmt();

        AstNode* tailp = rhsAssignp;
        if (valAssignp) {
            tailp->addNextHere(valAssignp);
            tailp = valAssignp;
        }
        if (enAssignp) {
            tailp->addNextHere(enAssignp);
            tailp = enAssignp;
        }
        tailp->addNextHere(stmtp);
        if (ForceState::hasPaths(*varInfop)) {
            // The force replaces the forces of paths below it, and of overlaid union members
            if (AstNodeStmt* const belowp
                = m_state.createReleaseBelow(*varInfop, lhsp, true, false)) {
                stmtp->addHereThisAsNext(belowp);
            }
            varInfop->m_writeStmtps.push_back(stmtp);
            varInfop->m_stmtPathps[stmtp] = varInfop->stmtPath(lhsp, info.m_rangeLsb);
        }
        if (varInfop->m_forceRdVscp && !info.m_skipRdRefresh) {
            stmtp->addNextHere(m_state.createForceRdUpdateStmt(*varInfop));
        }
        nodep->replaceWith(rhsAssignp);
        VL_DO_DANGLING(pushDeletep(nodep), nodep);
    }

    void visit(AstRelease* nodep) override {
        UINFO(2, "Converting release statement: " << nodep << "\n");

        AstNodeExpr* const lhsp = nodep->lhsp();
        AstVarRef* const lhsVarRefp = m_state.getOneVarRef(lhsp);
        AstVar* const releasedVarp = lhsVarRefp->varp();

        ForceState::VarForceInfo* const varInfop = m_state.getVarInfo(lhsVarRefp->varScopep());
        if (!varInfop) {
            VL_DO_DANGLING(pushDeletep(nodep->unlinkFrBack()), nodep);
            return;
        }
        if (removeUnsupportedPath(nodep, lhsp, m_state.doingAssign() ? "deassign" : "release"))
            return;
        UASSERT_OBJ(!varInfop->m_forces.empty(), nodep, "Var info for variable with no forces");

        FileLine* const flp = nodep->fileline();

        const ForceState::ForceRangeInfo rangeInfo
            = m_state.getForceRangeInfo(lhsp, releasedVarp, false);

        const AstSel* const selLhsp = VN_CAST(lhsp, Sel);
        const bool arrayBitSel
            = (rangeInfo.m_hasArraySel || !ForceState::isBitwiseDType(releasedVarp)) && selLhsp
              && rangeInfo.m_arrayInfo.m_hasBitSel && ForceState::isBitwiseDType(selLhsp->fromp())
              && (rangeInfo.m_padMsb - rangeInfo.m_padLsb + 1) < selLhsp->fromp()->width();
        AstCMethodHard* const releaseCallp = ForceState::newReleaseCall(
            *varInfop, flp, rangeInfo.m_rangeLsb, rangeInfo.m_rangeMsb);
        if (arrayBitSel) {
            releaseCallp->addPinsp(ForceState::makeConst32(flp, rangeInfo.m_padLsb));
            releaseCallp->addPinsp(ForceState::makeConst32(flp, rangeInfo.m_padMsb));
        }
        // forceVec.release(range_lsb, range_msb [, bit_lsb, bit_msb]);
        AstNodeStmt* const releasep = releaseCallp->makeStmt();

        AstAssign* clearEnp = nullptr;
        // Releases must also clear the external/public force-enable, but only for
        // directly forceable variables and only for non-array-select cases that use that external
        // force.
        if (releasedVarp->isForceable() && varInfop->m_forceEnVscp
            && rangeInfo.m_arrayInfo.empty()) {
            AstNodeExpr* const enWritep
                = new AstVarRef{flp, varInfop->m_forceEnVscp, VAccess::WRITE};
            if (ForceState::isBitwiseDType(releasedVarp)) {
                const int varWidth = releasedVarp->width();
                if (rangeInfo.m_rangeLsb == 0 && rangeInfo.m_rangeMsb == varWidth - 1) {
                    clearEnp
                        = new AstAssign{flp, enWritep, ForceState::makeZeroConst(nodep, varWidth)};
                } else {
                    // forceEn = forceEn & ~mask(range);
                    AstNodeExpr* const enReadp
                        = new AstVarRef{flp, varInfop->m_forceEnVscp, VAccess::READ};
                    AstConst* const maskConstp = ForceState::makeRangeMaskConst(
                        nodep, varWidth, rangeInfo.m_rangeLsb, rangeInfo.m_rangeMsb);
                    AstNodeExpr* const newEnp
                        = new AstAnd{flp, enReadp, new AstNot{flp, maskConstp}};
                    clearEnp = new AstAssign{flp, enWritep, newEnp};
                }
            } else {
                clearEnp = new AstAssign{flp, enWritep, ForceState::makeZeroConst(nodep, 1)};
            }
        }

        const AstSel* const selp = VN_CAST(lhsp, Sel);
        AstNodeExpr* const basep = selp ? selp->fromp() : lhsp;

        AstNode* stmtListp = releasep;
        if (clearEnp) {
            clearEnp->addNextHere(stmtListp);
            stmtListp = clearEnp;
        }
        const bool structVar = ForceState::hasPaths(*varInfop);
        if (structVar) {
            // Forces of the paths below, and of overlaid members of unions, are released
            // too.  As for the released path, if not continuously driven the variable first
            // takes their values.
            stmtListp = AstNode::addNextNull<AstNode, AstNode>(
                m_state.createReleaseBelow(*varInfop, lhsp, true, !releasedVarp->isContinuously()),
                stmtListp);
            varInfop->m_writeStmtps.push_back(releasep);
            varInfop->m_stmtPathps[releasep] = varInfop->stmtPath(lhsp, rangeInfo.m_rangeLsb);
        }

        // IEEE 1800-2023 10.6.2: When released, if the variable is not continuously driven,
        // it maintains its current value until the next procedural assignment.
        const bool fullBitwiseRelease
            = ForceState::isBitwiseDType(releasedVarp) && !rangeInfo.m_hasArraySel && !selp
              && rangeInfo.m_rangeLsb == 0 && rangeInfo.m_rangeMsb == releasedVarp->width() - 1;
        if (!releasedVarp->isContinuously()
            && !(m_state.doingAssign() && m_state.hasClockedWrite(releasedVarp)
                 && fullBitwiseRelease)) {
            // Member/struct paths on non-bitwise types do not lower to a plain VarRef/bit range,
            // so their current forced value is recovered via the same synthetic path index.
            // The whole variable is path 0, and is not read through the forces of other paths.
            // if (!continuously_driven) lhs = force_read_current(lhs_path);
            // forceVec.release(range);
            const bool hasOpaquePath = !ForceState::isBitwiseDType(releasedVarp);
            AstNodeExpr* forceReadp = nullptr;
            if (structVar) {
                forceReadp = m_state.createForcePathChain(*varInfop, basep);
                if (forceReadp && selp) forceReadp = ForceState::rebuildSelPath(lhsp, forceReadp);
            } else if (hasOpaquePath || rangeInfo.m_hasArraySel) {
                forceReadp = m_state.createForceReadIndexExpression(
                    *varInfop, basep, ForceState::makeConst32(flp, rangeInfo.m_rangeLsb));
                if (selp) { forceReadp = ForceState::rebuildSelPath(lhsp, forceReadp); }
            } else if (selp && releasedVarp->isWide() && !varInfop->m_forceRdVscp) {
                // Read back only the released bits
                AstVarRef* const readRefp = lhsVarRefp->cloneTreePure(false);
                readRefp->access(VAccess::READ);
                ForceState::markNonReplaceable(readRefp);
                forceReadp = m_state.createForceReadSelExpression(
                    *varInfop, m_state.addRhsValueReads(*varInfop, readRefp),
                    ForceState::makeConst32(flp, rangeInfo.m_rangeLsb), lhsp);
                ++m_releaseReadSels;
            } else {
                forceReadp
                    = selp ? ForceState::rebuildSelPath(
                                 lhsp, m_state.createForceReadExpression(*varInfop, lhsVarRefp))
                           : m_state.createForceReadExpression(*varInfop, lhsVarRefp);
            }
            if (forceReadp) {
                AstAssign* const assignp
                    = new AstAssign{flp, lhsp->cloneTreePure(false), forceReadp};
                // The read shadow update after the release covers this write
                if (structVar && !varInfop->m_forceRdVscp) {
                    ForceState::markNonReplaceable(ForceState::getOneVarRef(assignp->lhsp()));
                }
                assignp->addNextHere(stmtListp);
                stmtListp = assignp;
            }
        }

        if (varInfop->m_forceRdVscp)
            stmtListp->addNext(m_state.createForceRdUpdateStmt(*varInfop));

        nodep->replaceWith(stmtListp);
        VL_DO_DANGLING(pushDeletep(nodep), nodep);
    }

    void visit(AstNode* nodep) override { iterateChildren(nodep); }

public:
    ForceConvertVisitor(AstNetlist* nodep, ForceState& state)
        : m_state{state} {
        iterateAndNextNull(nodep->modulesp());
    }
    ~ForceConvertVisitor() override {
        V3Stats::addStat(m_state.doingAssign() ? "Deassign read-back sels"
                                               : "Release read-back sels",
                         m_releaseReadSels);
    }
};

//######################################################################
// ForceReplaceVisitor - Replace variable reads with force-aware reads

class ForceReplaceVisitor final : public VNVisitor {
    // NODE STATE
    //  AstVar::user4p       -> AstVar*.  The __VforceRemat variable holding its forced value
    //  AstVarScope::user4p  -> AstVarScope*.  The __VforceRemat variable holding its forced value
    const VNUser4InUse m_user4InUse;

    ForceState& m_state;  // Force state shared across passes
    VDouble0 m_nonOverlappingForceSels;  // Statistic tracking
    VDouble0 m_pathRdUpdateStmts;  // Statistic tracking
    AstNodeStmt* m_stmtp = nullptr;  // Current statement
    bool m_inLogic = false;  // Under logic

    // METHODS
    void iterateLogic(AstNode* nodep) {
        VL_RESTORER(m_inLogic);
        m_inLogic = true;
        iterateChildren(nodep);
    }

    // Return the __VforceRemat variable of the given variable
    static AstVar* getRematVarp(AstVar* varp) {
        if (AstVar* const rematVarp = VN_AS(varp->user4p(), Var)) return rematVarp;
        FileLine* const flp = varp->fileline();
        const std::string name = varp->name() + "__VforceRemat";
        AstVar* const rematVarp = new AstVar{flp, VVarType::VAR, name, varp->dtypep()};
        varp->addNextHere(rematVarp);
        varp->user4p(rematVarp);
        return rematVarp;
    }

    // Return the __VforceRemat variable of the given variable, which is computed by 'readp'
    AstVarScope* getRematVscp(AstVarScope* vscp, AstNodeExpr* readp) {
        if (AstVarScope* const rematVscp = VN_AS(vscp->user4p(), VarScope)) {
            VL_DO_DANGLING(pushDeletep(readp), readp);
            return rematVscp;
        }
        FileLine* const flp = readp->fileline();
        AstScope* const scopep = vscp->scopep();
        AstVarScope* const rematVscp = new AstVarScope{flp, scopep, getRematVarp(vscp->varp())};
        scopep->addVarsp(rematVscp);
        vscp->user4p(rematVscp);
        // always_comb <name>__VforceRemat = <force aware read>;
        AstVarRef* const lhsp = new AstVarRef{flp, rematVscp, VAccess::WRITE};
        AstAssign* const assignp = new AstAssign{flp, lhsp, readp};
        AstSenTree* const senTreep = new AstSenTree{flp, new AstSenItem{flp, AstSenItem::Combo{}}};
        AstActive* const activep = new AstActive{flp, "force-remat-update", senTreep};
        activep->senTreeStorep(senTreep);
        activep->addProcsp(new AstAlways{flp, VAlwaysKwd::ALWAYS, nullptr, assignp});
        scopep->addBlocksp(activep);
        return rematVscp;
    }

    // Note a statement that writes an unpacked struct variable, to update read shadows after
    void noteStructWrite(const AstVarRef* refp, AstNodeStmt* stmtp) {
        // The combinational block of a read shadow follows a non-blocking write
        if (!m_inLogic || !stmtp || VN_IS(stmtp, AssignDly)) return;
        if (!refp->access().isWriteOrRW()) return;
        ForceState::VarForceInfo* const varInfop = m_state.getVarInfo(refp->varScopep());
        if (!varInfop || !ForceState::hasPaths(*varInfop)) return;
        std::vector<AstNodeStmt*>& stmtps = varInfop->m_writeStmtps;
        if (stmtps.empty() || stmtps.back() != stmtp) stmtps.push_back(stmtp);
    }
    // As above for the target of a procedural continuous assignment or deassign, which is not
    // iterated, as its references are not replaced
    void noteStructWrites(AstNodeExpr* lhsp, AstNodeStmt* stmtp) {
        lhsp->foreach([&](const AstVarRef* refp) { noteStructWrite(refp, stmtp); });
    }

    // VISITORS
    void visit(AstNodeStmt* nodep) override {
        VL_RESTORER(m_stmtp);
        m_stmtp = nodep;
        iterateChildren(nodep);
    }
    void visit(AstAssign* nodep) override {
        VL_RESTORER(m_stmtp);
        m_stmtp = nodep;
        iterate(nodep->lhsp());
        iterate(nodep->rhsp());
        if (AstVarRef* const lhsp = VN_CAST(nodep->lhsp()->baseFromp(true), VarRef)) {
            if (AstNode* const updatep
                = m_state.createRhsUpdatesForWrite(nodep->fileline(), lhsp->varp())) {
                nodep->addNextHere(updatep);
            }
        }
    }
    void visit(AstAssignCont* nodep) override {
        VL_RESTORER(m_stmtp);
        m_stmtp = nodep;
        iterateAndNextNull(nodep->timingControlp());
        iterate(nodep->rhsp());
        noteStructWrites(nodep->lhsp(), nodep);
    }
    void visit(AstDeassign* nodep) override { noteStructWrites(nodep->lhsp(), nodep); }
    void visit(AstCFunc* nodep) override { iterateLogic(nodep); }
    void visit(AstNodeProcedure* nodep) override { iterateLogic(nodep); }
    void visit(AstAlways* nodep) override {
        if (nodep->keyword() == VAlwaysKwd::CONT_ASSIGN) {
            iterateChildren(nodep);
            return;
        }
        iterateLogic(nodep);
    }
    void visit(AstSenItem* nodep) override { iterateLogic(nodep); }
    void visit(AstSel* nodep) override {
        // Replace Sel on a wide with readSelI/Q/W to avoid materializing the full value
        AstVarRef* const refp = VN_CAST(nodep->fromp(), VarRef);
        if (!refp || m_state.isNotReplaceable(refp) || !refp->access().isReadOnly()) {
            visit(static_cast<AstNode*>(nodep));
            return;
        }

        AstVar* const varp = refp->varp();
        const ForceState::VarForceInfo* const varInfop = m_state.getVarInfo(refp->varScopep());
        if (!varInfop || varInfop->m_forceRdVscp || varInfop->m_forces.empty()
            || !ForceState::isBitwiseDType(varp) || !varp->dtypep()->isWide()) {
            visit(static_cast<AstNode*>(nodep));
            return;
        }

        if (const AstConst* const lsbConstp = VN_CAST(nodep->lsbp(), Const)) {
            const int selLsb = lsbConstp->toSInt();
            const int selMsb = selLsb + nodep->width() - 1;
            if (!varp->isSigPublic()
                && !ForceState::selOverlapsAnyForce(*varInfop, selLsb, selMsb)) {
                ++m_nonOverlappingForceSels;
                ForceState::markNonReplaceable(refp);
                visit(static_cast<AstNode*>(nodep));
                return;
            }
        }

        ForceState::markNonReplaceable(refp);
        AstVarRef* const refClonep = refp->cloneTreePure(false);
        ForceState::markNonReplaceable(refClonep);
        AstNodeExpr* const callp = m_state.createForceReadSelExpression(
            *varInfop, refClonep, nodep->lsbp()->cloneTreePure(false), nodep);
        nodep->replaceWith(callp);
        VL_DO_DANGLING(pushDeletep(nodep), nodep);
    }
    void visit(AstArraySel* nodep) override {
        if (const AstArraySel* const backSelp = VN_CAST(nodep->backp(), ArraySel)) {
            // Only the outermost selection of the array path should become a force-aware
            // read; inner selections along 'fromp' fold into the final flattened index.
            // A selection used as the index is a read in its own right, as in
            // 'mem[mem[0]]', so it must not be skipped here.
            if (backSelp->fromp() == nodep) {
                iterateChildren(nodep);
                return;
            }
        }

        // A select below a struct member is part of an opaque path
        AstVarRef* const baseRefp = VN_CAST(nodep->baseFromp(false), VarRef);
        if (!baseRefp) {
            visit(static_cast<AstNode*>(nodep));
            return;
        }
        AstVar* const varp = baseRefp->varp();
        const ForceState::VarForceInfo* const varInfop = m_state.getVarInfo(baseRefp->varScopep());
        // Skip non-forceable reads, reads we intentionally protected earlier, and intermediate
        // selections that still evaluate to an unpacked array rather than a scalar element.
        if (m_state.isNotReplaceable(baseRefp) || !varInfop
            || !ForceState::isUnpackedArrayDType(varp->dtypep())
            || VN_IS(nodep->dtypep()->skipRefp(), UnpackArrayDType)
            || ForceState::hasPaths(*varInfop)) {
            visit(static_cast<AstNode*>(nodep));  // May be an opaque path of a struct
            return;
        }

        if (!baseRefp->access().isReadOnly()) {
            iterateChildren(nodep);
            return;
        }
        if (m_state.doingAssign() && varInfop->m_forceRdVscp) {
            baseRefp->varp(varInfop->m_forceRdVscp->varp());
            baseRefp->varScopep(varInfop->m_forceRdVscp);
            iterateChildren(nodep);
            return;
        }
        const ForceState::ArraySelInfo arrayInfo = ForceState::getArraySelInfo(nodep);
        // Substitute forced reads inside the index expressions before anything is cloned,
        // so the fallback value and the flattened index use the same, force-aware index.
        // An index is an ordinary read, including when it reads the same array as in
        // 'mem[mem[0]]'.
        for (AstArraySel* const selp : arrayInfo.m_sels) iterateAndNextNull(selp->bitp());
        AstNodeExpr* const indexExprp
            = !varInfop->hasPathIndex()
                  ? ForceState::buildFlattenIndexExpr(nodep->fileline(), arrayInfo)
                  : ForceState::buildPathIndexExpr(nodep->fileline(), arrayInfo, 0);
        AstNodeExpr* const readExprp
            = m_state.createForceReadIndexExpression(*varInfop, nodep, indexExprp);
        nodep->replaceWith(readExprp);
        VL_DO_DANGLING(pushDeletep(nodep), nodep);
    }

    void visit(AstRtmdVar* nodep) override {
        if (!nodep->refp()) return;
        AstVarScope* const vscp = nodep->vscp();
        // A read of a forced variable is replaced with the force aware read expression
        AstNode* const newp = iterateSubtreeReturnEdits(nodep->refp());
        if (VN_IS(newp, VarRef)) return;
        // Descriptors read values from variables, so rematerialize it into one
        AstNodeExpr* const readp = VN_AS(newp->unlinkFrBack(), NodeExpr);
        AstVarScope* const rematVscp = getRematVscp(vscp, readp);
        nodep->refp(new AstVarRef{nodep->fileline(), rematVscp, VAccess::READ});
    }

    void visit(AstVarRef* nodep) override {
        if (m_state.isNotReplaceable(nodep)) return;
        noteStructWrite(nodep, m_stmtp);
        // The array an ArraySel selects from is left to visit(AstArraySel), which builds
        // the force-aware read for the whole select. The index is an ordinary read and
        // must still be substituted here, so check which child this is.
        if (const AstArraySel* const backSelp = VN_CAST(nodep->backp(), ArraySel)) {
            if (backSelp->fromp() == nodep) return;
        }

        ForceState::VarForceInfo* const varInfop = m_state.getVarInfo(nodep->varScopep());
        if (!varInfop) return;

        if (varInfop->m_forceRdVscp) {
            if (nodep->access().isRW()) {
                if (m_inLogic) {
                    nodep->v3warn(E_UNSUPPORTED,
                                  "Unsupported: Signals used via read-write reference cannot be "
                                  "forced");
                }
                return;
            }
            if (nodep->access().isReadOnly()) {
                // Inline the effective value so a blocking update to a continuous driver is
                // visible immediately. The __VforceRd shadow is updated only on the next event.
                AstNodeExpr* const readp
                    = m_state.createForceRdExpression(*varInfop, nodep->fileline());
                nodep->replaceWith(readp);
                VL_DO_DANGLING(pushDeletep(nodep), nodep);
                return;
            }
            if (m_inLogic && m_stmtp) {
                m_stmtp->addNextHere(m_state.createForceRdUpdateStmt(*varInfop));
            }
            return;
        }

        const bool structVar = ForceState::hasPaths(*varInfop);

        // For opaque member/struct paths we rewrite the outer path node instead of the base
        // VarRef, so leave the base reference alone and let visit(AstNode*) handle it.
        if (nodep->backp() && (VN_IS(nodep->backp(), Sel) || VN_IS(nodep->backp(), StructSel))
            && !ForceState::isBitwiseDType(nodep->varp())
            && !ForceState::isUnpackedArrayDType(nodep->varp()->dtypep())) {
            return;
        }

        UASSERT_OBJ(!varInfop->m_forces.empty(), nodep, "Var info for variable with no forces");

        if (nodep->access().isRW()) {
            nodep->v3warn(E_UNSUPPORTED,
                          "Unsupported: Signals used via read-write reference cannot be forced");
        } else if (nodep->access().isReadOnly()) {
            ForceState::markNonReplaceable(nodep);
            AstNodeExpr* const readExprp
                = structVar ? m_state.createForcePathRead(*varInfop, nodep)
                            : m_state.createForceReadExpression(*varInfop, nodep);
            if (!readExprp) return;
            nodep->replaceWith(readExprp);
            VL_DO_DANGLING(pushDeletep(nodep), nodep);
        }
    }

    // Reading a forced array element of a struct needs its index to be constant.  Return true
    // if warned
    static bool warnNonConstArraySel(const ForceState::VarForceInfo& varInfo, AstNodeExpr* exprp) {
        if (varInfo.m_aboveForcedArrays.empty()) return false;
        // Members of a union are overlaid, so any forced array element in it may be the one read
        AstNodeExpr* const unionp = ForceState::firstUnionp(exprp);
        const bool viaUnion = unionp && varInfo.isAboveForcedArray(unionp);
        for (const AstArraySel* const selp : ForceState::getArraySelInfo(exprp).m_memberSels) {
            if (VN_IS(selp->bitp(), Const)) continue;
            if (!viaUnion && !varInfo.isForcedArray(selp->fromp())) continue;
            selp->v3warn(E_UNSUPPORTED, "Unsupported: non-constant array index reading a "
                                        "struct with a forced array element: "
                                            << varInfo.m_varp->prettyNameQ());
            return true;  // Once per read
        }
        return false;
    }

    // Replace the read of a path of an unpacked struct variable, return true if done
    bool replaceStructPathRead(ForceState::VarForceInfo& varInfo, AstNodeExpr* exprp,
                               const AstVarRef* baseRefp) {
        if (!baseRefp->access().isReadOrRW()) return false;
        // A part-select selects from the read of the path
        AstNodeExpr* pathp = exprp;
        while (AstSel* const selp = VN_CAST(pathp, Sel)) pathp = selp->fromp();
        if (warnNonConstArraySel(varInfo, pathp) && baseRefp->access().isRW()) return false;
        // A read through a queue, associative array or method matches no forced path
        string key;
        if (!ForceState::VarForceInfo::buildForcePathKeyRecurse(pathp, key)) return false;
        if (baseRefp->access().isRW()) {
            // The reference is to the variable, so does not see a force that changes the read.
            // Only a path with an array select, or a forced path with one below it, is reported,
            // as a reference to other paths may only write them
            const bool hasArraySel = !ForceState::getArraySelInfo(pathp).empty();
            bool forced = false;
            for (const auto& below : varInfo.forcedPathsBelow(pathp, true)) {
                if (hasArraySel || !ForceState::getArraySelInfo(below.first).empty()) {
                    forced = true;
                }
            }
            for (AstNodeExpr* nodep = pathp; hasArraySel && nodep && !forced;
                 nodep = ForceState::pathFromp(nodep)) {
                forced = varInfo.forcedPathIndex(nodep) >= 0;
            }
            if (!forced) return false;
            exprp->v3warn(E_UNSUPPORTED, "Unsupported: reading a forced path through a "
                                         "read-write reference: "
                                             << varInfo.m_varp->prettyNameQ());
            return true;
        }
        // The read is handled here, so its indices are iterated here, once
        for (AstNodeExpr* nodep = exprp; nodep != pathp; nodep = VN_AS(nodep, Sel)->fromp()) {
            iterateAndNextNull(VN_AS(nodep, Sel)->lsbp());
        }
        for (AstNodeExpr* nodep = pathp; nodep; nodep = ForceState::pathFromp(nodep)) {
            if (AstNodeSel* const selp = VN_CAST(nodep, NodeSel)) iterateAndNextNull(selp->bitp());
        }
        // A member overlaid by a forced member of a union is read from the whole union
        const size_t unionPos = key.find("|U");
        if (unionPos != string::npos
            && varInfo.forcedPathsBelow(pathp, true).size()
                   != varInfo.forcedPathsBelow(pathp, false).size()) {
            while (ForceState::VarForceInfo::forcePathKey(pathp).size() > unionPos) {
                pathp = ForceState::pathFromp(pathp);
            }
        }
        if (AstNodeExpr* const readExprp = m_state.createForcePathRead(varInfo, pathp)) {
            pathp->replaceWith(readExprp);
            VL_DO_DANGLING(pushDeletep(pathp), pathp);
        }
        return true;
    }

    void visit(AstNode* nodep) override {
        if (ForceState::isOutermostOpaquePathSelector(nodep)) {
            // Handle the whole opaque path at its outermost node so we can assign one stable
            // synthetic force-path index to the full selection/member chain.
            AstNodeExpr* const exprp = VN_AS(nodep, NodeExpr);
            AstNode* const basep = exprp->baseFromp(true);
            AstVarRef* const baseRefp = VN_CAST(basep, VarRef);
            if (baseRefp) {
                AstVar* const varp = baseRefp->varp();
                if (!ForceState::isBitwiseDType(varp)) {
                    ForceState::VarForceInfo* const varInfop
                        = m_state.getVarInfo(baseRefp->varScopep());
                    if (!m_state.isNotReplaceable(baseRefp) && varInfop
                        && ForceState::hasPaths(*varInfop)) {
                        if (replaceStructPathRead(*varInfop, exprp, baseRefp)) return;
                    }
                }
            }
        }
        iterateChildren(nodep);
    }

public:
    explicit ForceReplaceVisitor(AstNetlist* nodep, ForceState& state)
        : m_state{state} {
        iterateAndNextNull(nodep->modulesp());
        m_pathRdUpdateStmts += m_state.addForcePathRdUpdates();
    }
    ~ForceReplaceVisitor() override {
        V3Stats::addStat("Non-overlapping force sels", m_nonOverlappingForceSels);
        V3Stats::addStat(m_state.doingAssign() ? "Assign read shadow update statements"
                                               : "Force read shadow update statements",
                         m_pathRdUpdateStmts);
    }
};
//######################################################################
//

//######################################################################
// V3Force - Main entry point

static void forceAllImpl(AstNetlist* nodep, ForceState::ForceHelperVarsByVar& helperVars,
                         ForceState::ProtectedVarRefSet& permanentlyProtected,
                         ForceState::BuiltVarScopeSet& forceRdUpdateBuilt) {
    UINFO(2, __FUNCTION__ << ":\n");
    if (!v3Global.hasForceableSignals()) return;
    {
        ForceState state{false, helperVars, permanentlyProtected, forceRdUpdateBuilt};
        { ForceDiscoveryVisitor{nodep, state}; }
        state.finalizeRhsVars();
        { ForceConvertVisitor{nodep, state}; }
        { ForceReplaceVisitor{nodep, state}; }
    }  // Destruct before checking
    V3Global::dumpCheckGlobalTree("force", 0, dumpTreeEitherLevel() >= 3);
}

static void assignAllImpl(AstNetlist* nodep, ForceState::ForceHelperVarsByVar& helperVars,
                          ForceState::ProtectedVarRefSet& permanentlyProtected,
                          ForceState::BuiltVarScopeSet& forceRdUpdateBuilt) {
    UINFO(2, __FUNCTION__ << ":\n");
    if (!v3Global.hasAssignDeassign()) return;

    std::vector<AstDeassign*> deassignps;
    nodep->foreach([&](AstDeassign* deassignp) { deassignps.push_back(deassignp); });
    for (AstDeassign* const deassignp : deassignps) splitDeassign(deassignp);

    std::vector<AstAssignCont*> assignContps;
    deassignps.clear();
    nodep->foreach([&](AstNodeStmt* nodep) {
        if (AstAssignCont* const assignContp = VN_CAST(nodep, AssignCont)) {
            assignContps.push_back(assignContp);
        } else if (AstDeassign* const deassignp = VN_CAST(nodep, Deassign)) {
            deassignps.push_back(deassignp);
        }
    });

    for (AstAssignCont* const assignp : assignContps) {
        assignp->replaceWith(new AstAssignForce{assignp->fileline(),
                                                assignp->lhsp()->unlinkFrBack(),
                                                assignp->rhsp()->unlinkFrBack()});
        VL_DO_DANGLING(assignp->deleteTree(), assignp);
    }
    for (AstDeassign* const deassignp : deassignps) {
        deassignp->replaceWith(
            new AstRelease{deassignp->fileline(), deassignp->lhsp()->cloneTreePure(true)});
        VL_DO_DANGLING(deassignp->deleteTree(), deassignp);
    }
    {
        ForceState state{true, helperVars, permanentlyProtected, forceRdUpdateBuilt};
        { ForceDiscoveryVisitor{nodep, state}; }
        state.finalizeRhsVars();
        { ForceConvertVisitor{nodep, state}; }
        { ForceReplaceVisitor{nodep, state}; }
    }  // Destruct before checking
    V3Global::dumpCheckGlobalTree("assign-deassign", 0, dumpTreeEitherLevel() >= 3);
}

void V3Force::forceAndAssignAll(AstNetlist* nodep) {
    const VNUser3InUse user3InUse;
    ForceState::ForceHelperVarsByVar helperVars;
    ForceState::ProtectedVarRefSet permanentlyProtected;
    ForceState::BuiltVarScopeSet forceRdUpdateBuilt;
    forceAllImpl(nodep, helperVars, permanentlyProtected, forceRdUpdateBuilt);
    assignAllImpl(nodep, helperVars, permanentlyProtected, forceRdUpdateBuilt);
}
