#include "utils.h"
#include <iostream>

namespace Utils {

// --- internal helpers ---

static llvm::Value* resolveLValueMemberAccess(CompilerContext& ctx, const std::string& objName, const std::string& memberName, bool forWrite) {
    if (ctx.symbol_table.count(objName) == 0) { return nullptr; }
    
    Symbol& sym = ctx.symbol_table[objName];
    if (sym.type->isStructTy() && sym.is_const && forWrite) {
         LOG_ERROR(ctx.fmtLoc() + "Cannot assign to member " + memberName + " of const variable " + objName);
         return nullptr;
    }

    llvm::Value* const basePtr = sym.alloca_inst; 
    std::string className;
    bool isPointer = false;
    if (!sym.className.empty()) {
        className = sym.className;
        isPointer = sym.type->isPointerTy();
    } else if (sym.type->isStructTy()) {
         llvm::StructType* const st = llvm::cast<llvm::StructType>(sym.type);
         if (st->hasName()) {
             className = st->getName().str();
             const size_t dotPos = className.rfind('.');
             if (dotPos != std::string::npos && className.find_first_not_of("0123456789", dotPos + 1) == std::string::npos) {
                 className = className.substr(0, dotPos);
             }
         }
    } else {
        // No other case.
    }

    if (!className.empty() && ctx.classes.count(className) != 0) {
        auto& classInfo = ctx.classes[className];
        if (classInfo.members.count(memberName) != 0) {
             auto& member = classInfo.members[memberName];
             const int32_t index = member.index;
             
             if (member.access == AccessLevel::Private && ctx.currentClassName != className) {
                 LOG_ERROR(ctx.fmtLoc() + "Cannot access private member " + memberName);
                 return nullptr;
             } else if (member.access == AccessLevel::Protected && ctx.currentClassName != className) {
                 LOG_ERROR(ctx.fmtLoc() + "Cannot access protected member " + memberName);
                 return nullptr;
             } else {
                 // No other case.
             }

             if (forWrite && member.is_const) {
                  LOG_ERROR(ctx.fmtLoc() + "Cannot assign to const member " + memberName);
                  return nullptr; 
             }
             
             llvm::Value* structPtr = basePtr;
             if (isPointer) {
                 if (sym.type->isPointerTy() && sym.element_type == nullptr) {
                     // Exception payload proxy case
                     structPtr = ctx.builder.CreateBitCast(basePtr, llvm::PointerType::getUnqual(classInfo.type), objName + "_cast");
                 } else {
                     structPtr = ctx.builder.CreateLoad(ctx.getLLVMType("ptr<" + className + ">"), basePtr, objName + "_ptr");
                 }
             }
             return ctx.builder.CreateStructGEP(classInfo.type, structPtr, index, "member_addr");
        }
        LOG_ERROR(ctx.fmtLoc() + "Member '" + memberName + "' not found in class '" + className + "' (total members: " + std::to_string(classInfo.members.size()) + ")");
        return nullptr;
    }
    LOG_ERROR(ctx.fmtLoc() + "Cannot access member '" + memberName + "' on '" + objName + "' (sym.className='" + sym.className + "', resolved className='" + className + "')");
    return nullptr;
}

static llvm::Value* resolveLValueArrayAccess(CompilerContext& ctx, const std::string& varName, const std::string& indexStr, CompilerContext::Evaluator evaluator, bool forWrite) {
    if (ctx.symbol_table.count(varName) == 0) { return nullptr; }
    Symbol& sym = ctx.symbol_table[varName];
    
    if (forWrite && sym.is_const) {
         LOG_ERROR(ctx.fmtLoc() + "Cannot modify element of const array/list");
         return nullptr;
    }
    
    const size_t colonPos = indexStr.find(':');
    if (colonPos != std::string::npos) {
        if (forWrite) { LOG_ERROR(ctx.fmtLoc() + "Slice assignment is not yet supported."); return nullptr; }
        
        std::string startStr = indexStr.substr(0, colonPos);
        std::string endStr = indexStr.substr(colonPos + 1);
        
        llvm::Value* const startVal = startStr.empty() ? ctx.builder.getInt32(0) : resolveValue(ctx, YAML::Node(startStr), evaluator);
        llvm::Value* endVal = nullptr;
        
        if (endStr.empty()) {
            if (sym.type->isArrayTy()) { endVal = ctx.builder.getInt32(sym.type->getArrayNumElements()); }
            else if (sym.type->isStructTy() && sym.type->getStructName().starts_with("list_")) { endVal = ListImpl::getSize(ctx, sym.alloca_inst); } else {
                // No other case.
            }
        } else {
            endVal = resolveValue(ctx, YAML::Node(endStr), evaluator);
        }
        
        if (sym.type->isArrayTy()) {
             LOG_ERROR(ctx.fmtLoc() + "Slicing not supported for fixed arrays yet.");
             return nullptr;
        } else if (sym.type->isStructTy() && sym.type->getStructName().starts_with("list_")) {
             return ListImpl::slice(ctx, sym.alloca_inst, startVal, endVal, sym.element_type);
        } else {
            // No other case.
        }
    }
     
    if (sym.type->isArrayTy()) {
        llvm::Value* const indexVal = resolveValue(ctx, YAML::Node(indexStr), evaluator); 
        std::vector<llvm::Value*> indices = {ctx.builder.getInt32(0), indexVal};
        return ctx.builder.CreateInBoundsGEP(sym.type, sym.alloca_inst, indices, varName + "_idx_" + indexStr);
    } else if (sym.type->isStructTy() && sym.type->getStructName().starts_with("list_")) {
         llvm::Value* const indexVal = resolveValue(ctx, YAML::Node(indexStr), evaluator);
         return ListImpl::getElementPtr(ctx, sym.alloca_inst, indexVal, sym.element_type);
    } else {
        // No other case.
    }
    return nullptr;
}


llvm::Value* resolveLValue(CompilerContext& ctx, const std::string& argStr, CompilerContext::Evaluator evaluator, bool forWrite) {
    // 1. Member Access
    const size_t dotPos = argStr.rfind('.');
    if (dotPos != std::string::npos) {
        return resolveLValueMemberAccess(ctx, argStr.substr(0, dotPos), argStr.substr(dotPos + 1), forWrite);
    }

    // 2. Array Access
    const size_t hyphenPos = argStr.rfind('-'); 
    if (hyphenPos != std::string::npos) {
        return resolveLValueArrayAccess(ctx, argStr.substr(0, hyphenPos), argStr.substr(hyphenPos + 1), evaluator, forWrite);
    }
    
    // 3. Simple variable
    if (ctx.symbol_table.count(argStr) != 0) {
        Symbol& sym = ctx.symbol_table[argStr];
        if (forWrite && sym.is_const) {
             LOG_ERROR(ctx.fmtLoc() + "Cannot assign to const variable '" + argStr + "'");
             return nullptr;
        }
        return sym.alloca_inst;
    }
    return nullptr;
}

static llvm::Value* resolvePropertyOrEnum(CompilerContext& ctx, const std::string& objName, const std::string& propName) {
     if (ctx.enums.count(objName) != 0) {
         auto& enumValues = ctx.enums[objName];
         if (enumValues.count(propName) != 0) {
             // Unused-enumerator analysis: ctx.enums is keyed by the qualified
             // name, matching enumDeclMembers — record the use directly. (spec/49)
             ctx.enumUsedMembers[objName].insert(propName);
             return ctx.builder.getInt32(enumValues[propName]);
         }
         LOG_ERROR(ctx.fmtLoc() + "Enum '" + objName + "' has no value '" + propName + "'");
         return ctx.builder.getInt32(0);
     }

     if (ctx.symbol_table.count(objName) != 0) {
         Symbol& sym = ctx.symbol_table[objName];
         if (sym.type->isStructTy() && sym.type->getStructName().starts_with("list_")) {
             if (propName == "len") { return ListImpl::getSize(ctx, sym.alloca_inst); }
             else if (propName == "empty") { return ctx.builder.CreateZExt(ListImpl::isEmpty(ctx, sym.alloca_inst), ctx.builder.getInt32Ty()); } else {
                 // No other case.
             }
         }
         else if (sym.type->isStructTy() && sym.type->getStructName().starts_with("map_")) {
              if (propName == "len") { return MapImpl::getSize(ctx, sym.alloca_inst, llvm::cast<llvm::StructType>(sym.type)); }
         } else {
             // No other case.
         }
     }
     
     if (ctx.classes.count(objName) != 0 && propName == "version") {
         return ctx.builder.getInt64(ctx.classes[objName].version);
     }
     return nullptr;
}

static llvm::Value* resolveLValueLoad(CompilerContext& ctx, const std::string& argStr, llvm::Value* lvalue) {
    if (ctx.symbol_table.count(argStr) != 0) {
         llvm::LoadInst* load = ctx.builder.CreateLoad(ctx.symbol_table[argStr].type, lvalue, argStr + "_val");
         if (ctx.symbol_table[argStr].is_volatile) { load->setVolatile(true); }
         return load;
    }
    
    const size_t hyphenPos = argStr.rfind('-');
    if (hyphenPos != std::string::npos) {
         std::string varName = argStr.substr(0, hyphenPos);
         if (ctx.symbol_table.count(varName) != 0) {
             llvm::Type* const type = ctx.symbol_table[varName].type;
             if (type->isArrayTy()) {
                 llvm::LoadInst* load = ctx.builder.CreateLoad(type->getArrayElementType(), lvalue, "arr_elem_load");
                 if (ctx.symbol_table[varName].is_volatile) { load->setVolatile(true); }
                 return load;
             } else if (type->isStructTy() && type->getStructName().starts_with("list_")) {
                  llvm::LoadInst* load = ctx.builder.CreateLoad(ctx.symbol_table[varName].element_type, lvalue, "list_elem_load");
                  if (ctx.symbol_table[varName].is_volatile) { load->setVolatile(true); }
                  return load;
             } else {
                 // No other case.
             }
         }
    }
    
    const size_t dotPos = argStr.rfind('.');
    if (dotPos != std::string::npos) {
         std::string objName = argStr.substr(0, dotPos);
         std::string memberName = argStr.substr(dotPos + 1);
         
         if (ctx.symbol_table.count(objName) != 0) {
             Symbol& sym = ctx.symbol_table[objName];
             std::string className;
             if (!sym.className.empty()) {
                 className = sym.className;
             } else if (sym.element_type != nullptr && sym.element_type->isStructTy()) {
                 className = sym.element_type->getStructName().str();
                 const size_t lastDot = className.rfind('.');
                 if (lastDot != std::string::npos && className.find_first_not_of("0123456789", lastDot + 1) == std::string::npos) {
                     className = className.substr(0, lastDot);
                 }
             } else {
                 // No other case.
             }
             
             if (!className.empty() && ctx.classes.count(className) != 0) {
                 auto& classInfo = ctx.classes[className];
                 if (classInfo.members.count(memberName) != 0) {
                      llvm::LoadInst* load = ctx.builder.CreateLoad(classInfo.members[memberName].type, lvalue, memberName + "_val");
                      if (classInfo.members[memberName].is_volatile) { load->setVolatile(true); }
                      return load;
                 }
             }
         }
    }
    return nullptr;
}


llvm::Value* resolveValue(CompilerContext& ctx, const YAML::Node& argNode, CompilerContext::Evaluator evaluator) {
    if (argNode.IsMap()) {
         if (evaluator) { return evaluator(ctx, argNode); }
         LOG_ERROR(ctx.fmtLoc() + "Cannot evaluate map without evaluator");
         return ctx.builder.getInt32(0);
    }

    std::string argStr = argNode.as<std::string>();
    
    // 1. Literal Integer
    try {
        size_t idx{};
        const int32_t val = std::stoi(argStr, &idx, 0);
        if (idx == argStr.length()) { return ctx.builder.getInt32(val); }
    } catch (...) {}

    // 2. Property Access or Enum Reference
    const size_t dotPos = argStr.rfind('.');
    if (dotPos != std::string::npos) {
         llvm::Value* const prop = resolvePropertyOrEnum(ctx, argStr.substr(0, dotPos), argStr.substr(dotPos + 1));
         if (prop != nullptr) { return prop; }
    }

    // 3. LValue Load
    llvm::Value* const lvalue = resolveLValue(ctx, argStr, evaluator);
    if (lvalue == nullptr) {
        if (ctx.symbol_table.count(argStr) != 0 || argStr.find('.') != std::string::npos || argStr.find('-') != std::string::npos) {
             // It's a known identifier or complex expression but resolveLValue failed (likely access violation)
             return ctx.builder.getInt32(0);
        }
    }
    else {
        llvm::Value* const loaded = resolveLValueLoad(ctx, argStr, lvalue);
        if (loaded != nullptr) { return loaded; }
        LOG_ERROR(ctx.fmtLoc() + "Could not determine type for load: " + argStr);
        return ctx.builder.getInt32(0);
    }
    
    // 4. String Literal Expansion
    if (argStr.find("${") != std::string::npos) {
        return StringUtils::expandExpression(ctx, argStr, evaluator); // evaluator or nullptr handled nicely now
    }
    
    return ctx.builder.CreateGlobalString(argStr);
}

} // namespace Utils
