
#include "server/gdshader_server.hpp"
#include "server/code_action_handler.hpp"
#include "server/project_manager.hpp"

#include "gdshader/semantics/semantic_analyzer.hpp"

#include "gdshader/semantics/visitors/formatter_visitor.hpp"
#include "gdshader/semantics/visitors/node_finder_visitor.hpp"
#include "gdshader/semantics/visitors/call_finder_visitor.hpp"
#include "gdshader/semantics/visitors/inlay_hint_visitor.hpp"
#include "gdshader/semantics/visitors/color_visitor.hpp"
#include "gdshader/semantics/visitors/semantic_token_visitor.hpp"

#include "gdshader/ast/ast.h"
#include "utils/logger.hpp"

#include <unordered_set>
#include <vector>

using namespace gdshader_lsp;

GdShaderServer::GdShaderServer(std::unique_ptr<lsp::Connection> conn) : connection(std::move(conn)), handler(*connection)
{
    registerHandlers();
    compilerThread = std::thread(&GdShaderServer::compilerLoop, this);
}

GdShaderServer::~GdShaderServer()
{
    running = false;
    if (compilerThread.joinable())
    {
        compilerThread.join();
    }
}

void GdShaderServer::run() 
{
    try {
        while (running) {
            handler.processIncomingMessages();
        }
    } catch (const std::exception& e) {
        SPDLOG_INFO("Session ended: ", e.what());
    }
}

void GdShaderServer::registerHandlers() {
    
    // --- LIFECYCLE: INITIALIZE ---
    handler.add<lsp::requests::Initialize>(
        [this](lsp::requests::Initialize::Params&& params) {
            
            if (!params.rootUri.isNull()) {
                std::string root = std::string(params.rootUri->path());
                #ifdef _WIN32
                    if (root.size() > 2 && root[0] == '/' && root[2] == ':' ) {
                        root = root.substr(1);
                    } 
                #endif

                ProjectManager::get_singleton()->setRootPath(root);
                SPDLOG_INFO("Project Root set to: {} from recevied path {}.", root, params.rootUri->path());
            }

            lsp::ServerCapabilities caps;

            // Text Document Sync
            lsp::TextDocumentSyncOptions syncOps;
            syncOps.openClose = true;
            syncOps.change = lsp::TextDocumentSyncKind::Incremental;
            caps.textDocumentSync = syncOps;

            // Completion
            lsp::CompletionOptions compOps;
            compOps.triggerCharacters = std::vector<std::string>{".", ":"};
            caps.completionProvider = compOps;

            // Semantic Tokens
            lsp::SemanticTokensOptions semOps;
            semOps.legend = lsp::SemanticTokensLegend{
                .tokenTypes = { "type", "struct", "parameter", "variable", "property", "function", "keyword", "number", "macro", "enumMember" },
                .tokenModifiers = { "declaration", "readonly" }
            };
            semOps.full = true;
            caps.semanticTokensProvider = semOps;

            // Signature Help
            lsp::SignatureHelpOptions sigOps;
            sigOps.triggerCharacters = std::vector<std::string>{"(", ","};
            caps.signatureHelpProvider = sigOps;

            // Others
            caps.referencesProvider = true;
            caps.renameProvider = true;
            caps.foldingRangeProvider = true;
            caps.inlayHintProvider = true;
            caps.workspaceSymbolProvider = true;
            caps.callHierarchyProvider = true;
            caps.colorProvider = true;
            caps.hoverProvider = true;
            caps.definitionProvider = true;
            caps.documentSymbolProvider = true;
            caps.documentHighlightProvider = true;
            caps.documentFormattingProvider = true;

            caps.codeActionProvider = true;

            return lsp::requests::Initialize::Result{
                .capabilities = caps,
                .serverInfo = lsp::InitializeResultServerInfo{
                    .name = "gdshader-lsp",
                    .version = "0.3.1"
                }
            };
        }
    );

    // --- SYNCHRONIZATION: DID OPEN ---
    handler.add<lsp::notifications::TextDocument_DidOpen>(
        [this](lsp::notifications::TextDocument_DidOpen::Params&& params) 
        {
            auto uri = params.textDocument.uri;
            std::string path = std::string(uri.path());
            #ifdef _WIN32
            if (path.size() > 2 && path[0] == '/' && path[2] == ':') path = path.substr(1);
            #endif

            SPDLOG_DEBUG("Opening file at path '{}'", path.c_str());

            auto pm = ProjectManager::get_singleton();
            auto su = pm->getUnit(path);

            su->unitMutex.lock();
            su->contentVersion++;
            pm->updateFile(path, params.textDocument.text);
            su->unitMutex.unlock();
            {
                std::lock_guard<std::mutex> lock(debounceMutex);
                dirtyFiles[path] = std::chrono::steady_clock::now();
            }
        }
    );

    // --- SYNCHRONIZATION: DID CHANGE ---
    handler.add<lsp::notifications::TextDocument_DidChange>(
        [this](lsp::notifications::TextDocument_DidChange::Params&& params) {
            
            if (params.contentChanges.empty()) return;

            auto uri = params.textDocument.uri;
            std::string path = std::string(uri.path());
            #ifdef _WIN32
            if (path.size() > 2 && path[0] == '/' && path[2] == ':') path = path.substr(1);
            #endif

            auto pm = ProjectManager::get_singleton();
            auto su = pm->getUnit(path);

            su->unitMutex.lock();
            std::string currentText = su->source_code;

            for (const auto& changeEvent : params.contentChanges) {
            
                std::visit([this, &currentText](auto&& change) {
                    using T = std::decay_t<decltype(change)>;
                    
                    if constexpr (std::is_same_v<T, lsp::TextDocumentContentChangeEvent_Range_Text>) {
                        
                        size_t startOff = positionToOffset(currentText, change.range.start.line, change.range.start.character);
                        size_t endOff   = positionToOffset(currentText, change.range.end.line, change.range.end.character);
                        
                        if (startOff <= currentText.length() && endOff <= currentText.length() && startOff <= endOff) {
                            currentText.replace(startOff, endOff - startOff, change.text);
                        }
                    } 
                    // Full doc sync fallback
                    else if constexpr (std::is_same_v<T, lsp::TextDocumentContentChangeEvent_Text>) {
                        currentText = change.text;
                    }
                    
                }, changeEvent);
            }

            su->contentVersion++;
            pm->updateFile(path, currentText);
            su->unitMutex.unlock();
            {
                std::lock_guard<std::mutex> lock(debounceMutex);
                dirtyFiles[path] = std::chrono::steady_clock::now();
            }
        }
    );

    // --- SYNCHRONIZATION: DID CLOSE ---
    handler.add<lsp::notifications::TextDocument_DidClose>(
        [this](lsp::notifications::TextDocument_DidClose::Params&& params) {
            lsp::DocumentUri uri = params.textDocument.uri;
        }
    );

    // --- FEATURE: HOVER ---
    handler.add<lsp::requests::TextDocument_Hover>(
        [this](lsp::requests::TextDocument_Hover::Params&& params) -> lsp::requests::TextDocument_Hover::Result
        {
            lsp::Hover hover;
            std::string path = std::string(params.textDocument.uri.path());
            #ifdef _WIN32
            if (path.size() > 2 && path[0] == '/' && path[2] == ':') path = path.substr(1);
            #endif

            auto pm = ProjectManager::get_singleton();
            auto su = pm->getUnit(path);
            if (!waitUntilCurrent(su)) { return hover; }

            su->unitMutex.lock();
            if (!su->symbols) {
                su->unitMutex.unlock();
                return hover;                
            }

            int line = params.position.line;
            int col = params.position.character;

            NodeFinderVisitor finder(line, col);
            su->ast->accept(finder);
            const ASTNode* target = finder.deepestNode;

            if (!target) {
                su->unitMutex.unlock();
                return hover;
            }

            std::string content = "";

            if (auto id = dynamic_cast<const IdentifierNode*>(target)) 
            {
                if (id->resolvedSymbol) {
                    content = "**" + id->name + "**\n\n";
                    if (id->resolvedSymbol->category == SymbolType::Function) {
                        content += "Return Type: `" + id->resolvedSymbol->returnType->toString() + "`\n";
                    } else if (id->evaluatedType) {
                        content += "Type: `" + id->evaluatedType->toString() + "`\n";
                    }
                    if (!id->resolvedSymbol->doc_string.empty()) content += "\n" + id->resolvedSymbol->doc_string;
                }
            } 

            else if (auto call = dynamic_cast<const FunctionCallNode*>(target)) 
            {
                std::vector<const Symbol*> overloads = su->symbols->lookupFunctions(call->functionName);
                if (!overloads.empty()) {
                    const Symbol* sym = overloads[0]; // Display the base function doc
                    content = "**" + sym->name + "**\n\n";
                    content += "Return Type: `" + (sym->returnType ? sym->returnType->toString() : "void") + "`\n";
                    if (!sym->doc_string.empty()) content += "\n" + sym->doc_string;
                }
            }

            else if (auto mem = dynamic_cast<const MemberAccessNode*>(target)) 
            {
                if (mem->evaluatedType) {
                    content = "**" + mem->member + "**\n\n";
                    content += "Type: `" + mem->evaluatedType->toString() + "`";
                }
            }

            else if (auto typeNode = dynamic_cast<const TypeNode*>(target)) 
            {
                content = "**Type**\n\n`" + typeNode->toString() + "`";
            }

            else
            {
                // FALLBACK: If we hovered over a Literal (like 1.0) or an operator, 
                // check if we are inside a function call's arguments
                CallFinderVisitor callFinder(line, col);
                su->ast->accept(callFinder);

                if (callFinder.activeCall) {
                    std::vector<const Symbol*> overloads = su->symbols->lookupFunctions(callFinder.activeCall->functionName);
                    if (!overloads.empty()) {
                        const Symbol* sym = overloads[0]; 
                        content = "**" + sym->name + "**\n\n";
                        content += "Return Type: `" + (sym->returnType ? sym->returnType->toString() : "void") + "`\n";
                        if (!sym->doc_string.empty()) content += "\n" + sym->doc_string;
                    }
                }
            }

            if (!content.empty()) {
                hover.contents = {
                    lsp::MarkupContent {
                        .kind = lsp::MarkupKind::Markdown,
                        .value = content
                    }
                };
            }

            su->unitMutex.unlock();
            return hover;
        }
    );

    // --- FEATURE: COMPLETION ---
    handler.add<lsp::requests::TextDocument_Completion>(
        [this](lsp::requests::TextDocument_Completion::Params&& params) -> lsp::requests::TextDocument_Completion::Result
        {            
            lsp::CompletionList result;
            result.isIncomplete = false;

            std::string path = std::string(params.textDocument.uri.path());
            #ifdef _WIN32
            if (path.size() > 2 && path[0] == '/' && path[2] == ':') path = path.substr(1);
            #endif

            auto pm = ProjectManager::get_singleton();
            auto su = pm->getUnit(path);
            if (!waitUntilCurrent(su)) { return result; }

            su->unitMutex.lock();
            if (!su->symbols || !su->ast) {
                su->unitMutex.unlock();
                SPDLOG_DEBUG("textDocument/completion failed: shader unit has no AST");
                return result;                
            }

            int line = params.position.line;
            int col = params.position.character;

            SPDLOG_DEBUG("textDocument/completion: path {}, line {}, col {}", path, line, col);

            // We still use the text buffer just to check if the trigger was a '.'
            std::string lineText = getLine(su->source_code, line);
            if (col > (int)lineText.length()) col = lineText.length();
            
            bool isDotTrigger = (col > 0 && lineText[col-1] == '.');

            // --- CASE A: DOT COMPLETION (Semantic) ---
            if (isDotTrigger) 
            {
                int targetCol = col - 2;
                if (targetCol < 0) targetCol = 0;

                NodeFinderVisitor finder(line, targetCol);
                su->ast->accept(finder);

                TypePtr t = nullptr;

                if (auto expr = dynamic_cast<const ExpressionNode*>(finder.deepestNode)) 
                {
                    if (expr->evaluatedType && expr->evaluatedType->kind != TypeKind::UNKNOWN) {
                        t = expr->evaluatedType;
                    }
                }
                
                // FALLBACK: If AST bounds were broken or type checker failed, extract string manually
                if (!t) {
                    std::string varName = "";
                    int i = col - 2;
                    while (i >= 0 && (std::isalnum(lineText[i]) || lineText[i] == '_')) {
                        varName = lineText[i] + varName;
                        i--;
                    }
                    if (!varName.empty()) {
                        const Symbol* sym = su->symbols->lookupAt(varName, line);
                        if (!sym) sym = su->symbols->lookupAt(varName, 99999);
                        if (sym && sym->type) t = sym->type;
                    }
                }

                // If the node before the dot is an expression, we already know its exact type!
                if (t && t->kind != TypeKind::UNKNOWN) 
                {
                    // 1. Vector Swizzling
                    if (t->kind == TypeKind::VECTOR) {
                        std::vector<std::string> swizzles = {"x", "y", "z", "w", "r", "g", "b", "a", "s", "t", "p", "q"};
                        
                        // Provide valid single-character swizzles for this vector size
                        for(int i = 0; i < t->componentCount; ++i) {
                            result.items.push_back(lsp::CompletionItem{
                                .label = swizzles[i],
                                .kind = lsp::CompletionItemKind::Field,
                                .detail = "float"
                            });
                            // Add rgba/stpq equivalents
                            result.items.push_back(lsp::CompletionItem{
                                .label = swizzles[i + 4],
                                .kind = lsp::CompletionItemKind::Field,
                                .detail = "float"
                            });
                        }
                    }
                    // 2. Struct Members
                    else if (t->kind == TypeKind::STRUCT) {
                        for(const auto& member : t->members) {
                            result.items.push_back(lsp::CompletionItem{
                                .label = member.first,
                                .kind = lsp::CompletionItemKind::Field,
                                .detail = member.second->toString()
                            });
                        }
                    }
                }
                
                su->unitMutex.unlock();
                return result;
            }

            // --- CASE B: GLOBAL COMPLETION ---
            
            std::vector<Symbol> visible = su->symbols->getVisibleSymbolsAt(line);
            std::unordered_set<std::string> seen_functions; 

            for (const auto& s : visible) {
                
                // DEDUPLICATION CHECK
                if (s.category == SymbolType::Function || s.category == SymbolType::Builtin) {
                    if (seen_functions.count(s.name)) continue; 
                    seen_functions.insert(s.name);
                }

                lsp::CompletionItem item;
                item.label = s.name;
                
                if (s.category == SymbolType::Function || s.category == SymbolType::Builtin) {
                    item.kind = lsp::CompletionItemKind::Function;
                    item.detail = s.returnType ? s.returnType->toString() : "void";
                    
                    item.insertTextFormat = lsp::InsertTextFormat::Snippet;
                    std::string insertionText = s.name + "(";
                    
                    for(size_t i=0; i<s.parameterTypes.size(); ++i) {
                        if (i > 0) insertionText += ", ";
                        insertionText += "${" + std::to_string(i+1) + ":" + s.parameterNames[i] + "}";
                    }
                    insertionText += ")";
                    item.insertText = insertionText;
                } 
                else if (s.category == SymbolType::Struct) {
                    item.kind = lsp::CompletionItemKind::Struct;
                    item.insertText = s.name; 
                }
                else {
                    item.kind = (s.category == SymbolType::Uniform || s.mutability == Mutability::ReadOnly)
                                ? lsp::CompletionItemKind::Constant 
                                : lsp::CompletionItemKind::Variable;
                                
                    item.detail = s.type ? s.type->toString() : "unknown";
                    item.insertText = s.name;
                }

                result.items.push_back(item);
            }

            su->unitMutex.unlock();
            return result;
        }
    );
    
    // --- FEATURE: DEFINITION ---
    handler.add<lsp::requests::TextDocument_Definition>(
        [this](lsp::requests::TextDocument_Definition::Params&& params) -> lsp::requests::TextDocument_Definition::Result
        {
            lsp::Location loc;
            std::string path = std::string(params.textDocument.uri.path());
            #ifdef _WIN32
            if (path.size() > 2 && path[0] == '/' && path[2] == ':') path = path.substr(1);
            #endif

            auto pm = ProjectManager::get_singleton();
            auto su = pm->getUnit(path);
            if (!waitUntilCurrent(su)) { return loc; }

            su->unitMutex.lock();
            if (!su->symbols) {
                su->unitMutex.unlock();
                return loc;                
            }

            NodeFinderVisitor finder(params.position.line, params.position.character);
            su->ast->accept(finder);

            if (auto id = dynamic_cast<const IdentifierNode*>(finder.deepestNode)) 
            {
                const Symbol* sym = id->resolvedSymbol;

                if (!sym) sym = su->symbols->lookupAt(id->name, params.position.line);
                if (!sym) sym = su->symbols->lookupAt(id->name, 99999);

                if (sym) {

                    loc.uri = params.textDocument.uri;
                    loc.range.start = lsp::Position{(unsigned)sym->definition.startLine, (unsigned)sym->definition.startCol};
                    loc.range.end   = lsp::Position{(unsigned)sym->definition.startLine, (unsigned)sym->definition.endCol};
                    
                    su->unitMutex.unlock();
                    return loc;
                }
            }

            else if (auto call = dynamic_cast<const FunctionCallNode*>(finder.deepestNode)) 
            {
                const Symbol* sym = su->symbols->lookupAt(call->functionName, params.position.line);
                if (!sym) sym = su->symbols->lookupAt(call->functionName, 99999);

                if (sym && sym->definition.startLine >= 0) {
                    loc.uri = params.textDocument.uri;
                    loc.range.start = lsp::Position{(unsigned)sym->definition.startLine, (unsigned)sym->definition.startCol};
                    loc.range.end   = lsp::Position{(unsigned)sym->definition.endLine, (unsigned)sym->definition.endCol};
                    su->unitMutex.unlock();
                    return loc;
                }
            }

            else if (auto varDecl = dynamic_cast<const VariableDeclNode*>(finder.deepestNode)) {
                loc.uri = params.textDocument.uri;
                loc.range.start = lsp::Position{(unsigned)varDecl->nameRange.startLine, (unsigned)varDecl->nameRange.startCol};
                loc.range.end   = lsp::Position{(unsigned)varDecl->nameRange.endLine, (unsigned)varDecl->nameRange.endCol};
                su->unitMutex.unlock();
                return loc;
            }

            su->unitMutex.unlock();
            return nullptr;
        }
    );

    // --- FEATURE: SIGNATURE HELP ---
    handler.add<lsp::requests::TextDocument_SignatureHelp>(
        [this](lsp::requests::TextDocument_SignatureHelp::Params&& params) -> lsp::requests::TextDocument_SignatureHelp::Result
        {
            lsp::SignatureHelp help;
            std::string path = std::string(params.textDocument.uri.path());
            #ifdef _WIN32
            if (path.size() > 2 && path[0] == '/' && path[2] == ':') path = path.substr(1);
            #endif

            auto pm = ProjectManager::get_singleton();
            auto su = pm->getUnit(path);
            if (!waitUntilCurrent(su)) { return help; }

            su->unitMutex.lock();
            if (!su->symbols) {
                su->unitMutex.unlock();
                return help;                
            }

            int line = params.position.line;
            int col = params.position.character;

            CallFinderVisitor finder(line, col);
            su->ast->accept(finder);

            if (!finder.activeCall && !finder.activeConstructor) {
                su->unitMutex.unlock();
                return nullptr;
            }

            std::string funcName = "";
            const std::vector<std::unique_ptr<ExpressionNode>>* args = nullptr;

            if (finder.activeCall) {
                funcName = finder.activeCall->functionName;
                args = &finder.activeCall->arguments;
            } else if (finder.activeConstructor) {
                funcName = finder.activeConstructor->typeName;
                args = &finder.activeConstructor->arguments;
            }

            // 2. Calculate Active Argument Index semantically
            int argIndex = 0;
            if (args) {
                for (size_t i = 0; i < args->size(); i++) {
                    const auto& arg = (*args)[i];
                    if (!arg) continue;
                    
                    // If the cursor is before or inside this argument's end bound
                    if (line < arg->range.endLine || (line == arg->range.endLine && col <= arg->range.endCol)) {
                        argIndex = i;
                        break;
                    }
                    // Default to the next argument if we have passed this one
                    argIndex = i + 1; 
                }
            }

            help.activeParameter = argIndex;
            help.activeSignature = 0; 

            // 3A. Handle Standard Function Calls
            if (finder.activeCall) 
            {
                std::vector<const Symbol*> overloads = su->symbols->lookupFunctions(funcName);
                if (overloads.empty()) {
                    su->unitMutex.unlock();
                    return nullptr;
                }

                // Best-fit heuristic based on argument count
                for (size_t i = 0; i < overloads.size(); ++i) {
                    if ((int)overloads[i]->parameterTypes.size() > argIndex) {
                        help.activeSignature = i;
                        break; 
                    }
                }

                for (const auto* sym : overloads) {
                    lsp::SignatureInformation sigInfo;
                    
                    std::string returnStr = sym->returnType ? sym->returnType->toString() : "void";
                    std::string label = returnStr + " " + sym->name + "(";
                    
                    std::vector<lsp::ParameterInformation> paramsInfo;
                    
                    for (size_t i = 0; i < sym->parameterTypes.size(); ++i) {
                        std::string pType = sym->parameterTypes[i]->toString();
                        
                        // Use actual parsed argument names, fallback to arg0, arg1
                        std::string pName = (i < sym->parameterNames.size()) ? sym->parameterNames[i] : ("arg" + std::to_string(i));
                        std::string paramLabel = pType + " " + pName;
                        
                        if (i > 0) label += ", ";
                        
                        paramsInfo.push_back(lsp::ParameterInformation{ .label = paramLabel });
                        label += paramLabel;
                    }
                    label += ")";

                    sigInfo.label = label;
                    if (!sym->doc_string.empty()) {
                        sigInfo.documentation = lsp::MarkupContent{
                            .kind = lsp::MarkupKind::Markdown,
                            .value = sym->doc_string
                        };
                    }
                    sigInfo.parameters = paramsInfo;
                    help.signatures.push_back(sigInfo);
                }
            }

            else if (finder.activeConstructor) 
            {
                TypePtr t = su->types.getType(funcName);
                if (t->kind == TypeKind::STRUCT) {
                    lsp::SignatureInformation sigInfo;
                    std::string label = funcName + "(";
                    std::vector<lsp::ParameterInformation> paramsInfo;

                    for (size_t i = 0; i < t->members.size(); ++i) {
                        std::string pName = t->members[i].first;
                        std::string pType = t->members[i].second->toString();
                        std::string paramLabel = pType + " " + pName;

                        if (i > 0) label += ", ";
                        
                        paramsInfo.push_back(lsp::ParameterInformation{ .label = paramLabel });
                        label += paramLabel;
                    }
                    label += ")";
                    
                    sigInfo.label = label;
                    sigInfo.parameters = paramsInfo;
                    help.signatures.push_back(sigInfo);
                }
            }

            su->unitMutex.unlock();
            return help;
        }
    );

    // --- FEATURE: DOCUMENT SYMBOL ---
    handler.add<lsp::requests::TextDocument_DocumentSymbol>(
        [this](lsp::requests::TextDocument_DocumentSymbol::Params&& params) -> lsp::requests::TextDocument_DocumentSymbol::Result
        {
            std::string path = std::string(params.textDocument.uri.path());
            #ifdef _WIN32
            if (path.size() > 2 && path[0] == '/' && path[2] == ':') path = path.substr(1);
            #endif

            auto pm = ProjectManager::get_singleton();
            auto su = pm->getUnit(path);
            if (!waitUntilCurrent(su)) { return nullptr; }

            su->unitMutex.lock();
            if (!su->symbols) {
                su->unitMutex.unlock();
                return nullptr;                
            }
            
            // Generate symbol tree from the AST
            std::vector<lsp::DocumentSymbol> symbols = getDocumentSymbols(su->ast.get());
            su->unitMutex.unlock();
            return symbols;
        }
    );

    // --- FEATURE: SEMANTIC TOKENS ---
    handler.add<lsp::requests::TextDocument_SemanticTokens_Full>(
        [this](lsp::requests::TextDocument_SemanticTokens_Full::Params&& params) -> lsp::requests::TextDocument_SemanticTokens_Full::Result 
        {
            lsp::requests::TextDocument_SemanticTokens_Full::Result result;
            
            std::string path = std::string(params.textDocument.uri.path());
            #ifdef _WIN32
            if (path.size() > 2 && path[0] == '/' && path[2] == ':') path = path.substr(1);
            #endif

            auto pm = ProjectManager::get_singleton();
            auto su = pm->getUnit(path);
            if (!waitUntilCurrent(su)) { return result; }

            su->unitMutex.lock();
            if (!su->ast) {
                su->unitMutex.unlock();
                return result;                
            }

            // 1. Traverse AST to collect context-aware tokens
            SemanticTokenVisitor visitor;
            su->ast->accept(visitor);

            // 2. Sort tokens by position (LSP requires strict ordering)
            std::sort(visitor.tokens.begin(), visitor.tokens.end());

            // 3. Compute Line & Char Deltas
            std::vector<unsigned int> data;
            int prevLine = 0;
            int prevCol = 0;

            for (const auto& token : visitor.tokens) {
                int deltaLine = token.line - prevLine;
                int deltaCol = deltaLine == 0 ? token.col - prevCol : token.col;
                
                // Safety check: LSP will crash the editor if deltas are negative
                if (deltaLine < 0 || deltaCol < 0) continue; 

                data.push_back(deltaLine);
                data.push_back(deltaCol);
                data.push_back(token.length);
                data.push_back(token.type);
                data.push_back(token.modifiers);

                prevLine = token.line;
                prevCol = token.col;
            }

            lsp::SemanticTokens semantic_tokens_obj;
            semantic_tokens_obj.data = data;

            result = semantic_tokens_obj;
            
            su->unitMutex.unlock();
            return result;
        }
    );

    // --- FEATURE: DOCUMENT HIGHLIGHT ---
    handler.add<lsp::requests::TextDocument_DocumentHighlight>(
        [this](lsp::requests::TextDocument_DocumentHighlight::Params&& params) -> lsp::requests::TextDocument_DocumentHighlight::Result 
        {
            std::vector<lsp::DocumentHighlight> result;
            std::string path = std::string(params.textDocument.uri.path());
            #ifdef _WIN32
            if (path.size() > 2 && path[0] == '/' && path[2] == ':') path = path.substr(1);
            #endif

            auto pm = ProjectManager::get_singleton();
            auto su = pm->getUnit(path);
            if (!waitUntilCurrent(su)) { return result; }
            
            su->unitMutex.lock();
            if (!su->symbols) {
                su->unitMutex.unlock();
                return result;                
            }

            NodeFinderVisitor finder(params.position.line, params.position.character);
            su->ast->accept(finder);

            if (auto id = dynamic_cast<const IdentifierNode*>(finder.deepestNode)) 
            {
                const Symbol* sym = id->resolvedSymbol;

                if (!sym) sym = su->symbols->lookupAt(id->name, params.position.line);
                if (!sym) sym = su->symbols->lookupAt(id->name, 99999);

                if (sym) {
                    if (sym->definition.startLine >= 0) {
                        int defLine = sym->definition.startLine;
                        result.push_back(lsp::DocumentHighlight{
                            .range = lsp::Range{
                                .start = { (unsigned)defLine, (unsigned)sym->definition.startCol },
                                .end   = { (unsigned)defLine, (unsigned)(sym->definition.endCol) }
                            },
                            .kind = lsp::DocumentHighlightKind::Text
                        });
                    }

                    for (const auto& usage : sym->references) {
                        int useLine = usage.startLine;
                        result.push_back(lsp::DocumentHighlight{
                            .range = lsp::Range{
                                .start = { (unsigned)useLine, (unsigned)usage.startCol },
                                .end   = { (unsigned)useLine, (unsigned)(usage.endCol) }
                            },
                            .kind = lsp::DocumentHighlightKind::Read
                        });
                    }
                }
            }

            su->unitMutex.unlock();
            return result;
        }
    );

    // --- FEATURE: TEXTDOCUMENT_RENAME ---
    handler.add<lsp::requests::TextDocument_Rename>(
        [this](lsp::requests::TextDocument_Rename::Params&& params) -> lsp::requests::TextDocument_Rename::Result
        {
            lsp::WorkspaceEdit result;

            std::string path = std::string(params.textDocument.uri.path());
            #ifdef _WIN32
            if (path.size() > 2 && path[0] == '/' && path[2] == ':') path = path.substr(1);
            #endif

            auto pm = ProjectManager::get_singleton();
            auto su = pm->getUnit(path);
            if (!waitUntilCurrent(su)) { return result; }
            
            su->unitMutex.lock();
            if (!su->symbols) {
                su->unitMutex.unlock();
                return result;                
            }

            NodeFinderVisitor finder(params.position.line, params.position.character);
            su->ast->accept(finder);

            std::string search_name = "";
            const Symbol* sym = nullptr;

            if (auto id = dynamic_cast<const IdentifierNode*>(finder.deepestNode)) {
                sym = id->resolvedSymbol;
                search_name = id->name;
            } else if (auto call = dynamic_cast<const FunctionCallNode*>(finder.deepestNode)) {
                search_name = call->functionName;
            } else if (auto func = dynamic_cast<const FunctionNode*>(finder.deepestNode)) {
                search_name = func->name;
            } else if (auto varDecl = dynamic_cast<const VariableDeclNode*>(finder.deepestNode)) {
                search_name = varDecl->name;
            }

            if (!sym && !search_name.empty()) {
                sym = su->symbols->lookupAt(search_name, params.position.line);
                if (!sym) sym = su->symbols->lookupAt(search_name, 99999);
            }

            if (sym) {

                if (sym) {

                    // Safety: Don't rename built-ins
                    if (sym->category == SymbolType::Builtin) {
                        SPDLOG_WARN("Cannot rename builtins!");
                        su->unitMutex.unlock();
                        return result;
                    }

                    std::string origin_path = sym->source_path.empty() ? path : sym->source_path;
                    
                    std::vector<std::string> affected_files = pm->getDependentFiles(origin_path);
                    affected_files.push_back(origin_path);
                    
                    // Unlock the current unit, we are about to iterate over multiple units
                    su->unitMutex.unlock();
                    result.changes.emplace();

                    for (const std::string& target_path : affected_files) 
                    {
                        auto target_unit = pm->getUnit(target_path);
                        if (!waitUntilCurrent(target_unit)) continue;
                        
                        std::lock_guard<std::mutex> lock(target_unit->unitMutex);
                        if (!target_unit->symbols) continue;

                        const Symbol* local_sym = target_unit->symbols->lookupAt(sym->name, 99999);
                        if (!local_sym) continue;

                        std::vector<lsp::TextEdit> file_edits;
                    
                        if (target_path == origin_path && local_sym->definition.startLine >= 0) {
                            std::string line_text = getLine(target_unit->source_code, local_sym->definition.startLine);
                            size_t name_pos = line_text.find(local_sym->name);
                            
                            if (name_pos != std::string::npos) {
                                file_edits.push_back(lsp::TextEdit{
                                    .range = lsp::Range{
                                        .start = { (unsigned)local_sym->definition.startLine, (unsigned)name_pos },
                                        .end   = { (unsigned)local_sym->definition.startLine, (unsigned)(name_pos + local_sym->name.length()) }
                                    },
                                    .newText = params.newName
                                });
                            }
                        }

                        // Apply usages normally
                        for (const auto& usage : local_sym->references) {
                            file_edits.push_back(lsp::TextEdit{
                                .range = lsp::Range{
                                    .start = { (unsigned)usage.startLine, (unsigned)usage.startCol },
                                    .end   = { (unsigned)usage.startLine, (unsigned)usage.endCol }
                                },
                                .newText = params.newName
                            });
                        }

                        if (!file_edits.empty()) {
                            lsp::DocumentUri target_uri = lsp::DocumentUri::fromPath(target_path);
                            (*result.changes)[target_uri] = file_edits;
                        }
                    }
                    
                    return result; // Early return since we handled everything
                }
            }
            su->unitMutex.unlock();
            return result;
        }
    );

    // --- FEATURE: REFERENCES ---
    handler.add<lsp::requests::TextDocument_References>(
        [this](lsp::requests::TextDocument_References::Params&& params) -> lsp::requests::TextDocument_References::Result
        {
            std::vector<lsp::Location> result;
            
            std::string path = std::string(params.textDocument.uri.path());
            #ifdef _WIN32
            if (path.size() > 2 && path[0] == '/' && path[2] == ':') path = path.substr(1);
            #endif

            auto pm = ProjectManager::get_singleton();
            auto su = pm->getUnit(path);
            if (!waitUntilCurrent(su)) { return result; }

            su->unitMutex.lock();
            if (!su->symbols) {
                su->unitMutex.unlock();
                return result;                
            }

            NodeFinderVisitor finder(params.position.line, params.position.character);
            su->ast->accept(finder);

            if (auto id = dynamic_cast<const IdentifierNode*>(finder.deepestNode)) 
            {
                const Symbol* sym = id->resolvedSymbol;

                if (!sym) sym = su->symbols->lookupAt(id->name, params.position.line);
                if (!sym) sym = su->symbols->lookupAt(id->name, 99999);

                if (sym) {

                    // 1. Add Definition
                    if (params.context.includeDeclaration && sym->definition.startLine >= 0) {
                        int defLine = sym->definition.startLine;
                        result.push_back(lsp::Location{
                            .uri = params.textDocument.uri,
                            .range = lsp::Range{
                                .start = { (unsigned)defLine, (unsigned)sym->definition.startCol },
                                .end   = { (unsigned)defLine, (unsigned)(sym->definition.endCol) }
                            }
                        });
                    }

                    // 2. Add Usages
                    for (const auto& usage : sym->references) {
                        int useLine = usage.startLine;
                        result.push_back(lsp::Location{
                            .uri = params.textDocument.uri,
                            .range = lsp::Range{
                                .start = { (unsigned)useLine, (unsigned)usage.startCol },
                                .end   = { (unsigned)useLine, (unsigned)(usage.endCol) }
                            }
                        });
                    }
                }
            }

            su->unitMutex.unlock();
            return result;
        }
    );

    // --- FEATURE: FOLDING RANGES ---
    handler.add<lsp::requests::TextDocument_FoldingRange>(
        [this](lsp::requests::TextDocument_FoldingRange::Params&& params) -> lsp::requests::TextDocument_FoldingRange::Result 
        {
            std::vector<lsp::FoldingRange> result;

            std::string path = std::string(params.textDocument.uri.path());
            #ifdef _WIN32
            if (path.size() > 2 && path[0] == '/' && path[2] == ':') path = path.substr(1);
            #endif

            auto pm = ProjectManager::get_singleton();
            auto su = pm->getUnit(path);
            if (!waitUntilCurrent(su)) { return result; }

            su->unitMutex.lock();
            if (su->ast) {
                collectFoldingRanges(su->ast.get(), result);
            }
            su->unitMutex.unlock();

            return result;
        }
    );

    // --- FEATURE: INLAY HINTS ---
    handler.add<lsp::requests::TextDocument_InlayHint>(
        [this](lsp::requests::TextDocument_InlayHint::Params&& params) -> lsp::requests::TextDocument_InlayHint::Result
        {
            std::vector<lsp::InlayHint> hints;
            
            std::string path = std::string(params.textDocument.uri.path());
            #ifdef _WIN32
            if (path.size() > 2 && path[0] == '/' && path[2] == ':') path = path.substr(1);
            #endif

            auto pm = ProjectManager::get_singleton();
            auto su = pm->getUnit(path);
            if (!waitUntilCurrent(su)) { return hints; }

            su->unitMutex.lock();
            if (!su->ast || !su->symbols) 
            {
                su->unitMutex.unlock();
                return hints;
            }

            InlayHintVisitor visitor(hints, su->symbols.get(), &su->types, params.range);
            su->ast->accept(visitor);

            su->unitMutex.unlock();

            return hints;
        }
    );

    // --- FEATURE: DODCUMENT COLOR
    handler.add<lsp::requests::TextDocument_DocumentColor>(
        [this](lsp::requests::TextDocument_DocumentColor::Params&& params) -> lsp::requests::TextDocument_DocumentColor::Result
        {
            std::vector<lsp::ColorInformation> colors;
            
            std::string path = std::string(params.textDocument.uri.path());
            #ifdef _WIN32
            if (path.size() > 2 && path[0] == '/' && path[2] == ':') path = path.substr(1);
            #endif

            auto pm = ProjectManager::get_singleton();
            auto su = pm->getUnit(path);
            if (!waitUntilCurrent(su)) { return colors; }

            su->unitMutex.lock();
            if (!su->ast) {
                su->unitMutex.unlock();
                return colors;
            }

            ColorVisitor visitor(colors);
            su->ast->accept(visitor);
            
            su->unitMutex.unlock();
            return colors;
        }
    );

    // --- FEATURE: COLOR PRESENTATION ---
    handler.add<lsp::requests::TextDocument_ColorPresentation>(
        [this](lsp::requests::TextDocument_ColorPresentation::Params&& params) -> lsp::requests::TextDocument_ColorPresentation::Result
        {
            std::vector<lsp::ColorPresentation> presentations;
            
            // Format the floats
            std::string r = std::to_string(params.color.red);
            std::string g = std::to_string(params.color.green);
            std::string b = std::to_string(params.color.blue);
            std::string a = std::to_string(params.color.alpha);

            // Helper to strip trailing zeros, but keep the decimal (e.g., 1.0)
            auto trim = [](std::string& s) {
                s.erase(s.find_last_not_of('0') + 1, std::string::npos);
                if (s.back() == '.') s += "0";
            };
            trim(r); trim(g); trim(b); trim(a);

            // Suggest both vec3 and vec4 formats. The editor will let the user pick, 
            // or default to the first one depending on the client.
            lsp::ColorPresentation vec4Pres;
            vec4Pres.label = "vec4(" + r + ", " + g + ", " + b + ", " + a + ")";
            vec4Pres.textEdit = lsp::TextEdit{params.range, vec4Pres.label};
            presentations.push_back(vec4Pres);

            lsp::ColorPresentation vec3Pres;
            vec3Pres.label = "vec3(" + r + ", " + g + ", " + b + ")";
            vec3Pres.textEdit = lsp::TextEdit{params.range, vec3Pres.label};
            presentations.push_back(vec3Pres);

            return presentations;
        }
    );

    // --- FEATURE: TEXTDOCUMENT_FORMATTING ---
    handler.add<lsp::requests::TextDocument_Formatting>(
        [this](lsp::requests::TextDocument_Formatting::Params&& params) -> lsp::requests::TextDocument_Formatting::Result
        {
            std::vector<lsp::TextEdit> result;
            
            std::string path = std::string(params.textDocument.uri.path());
            #ifdef _WIN32
            if (path.size() > 2 && path[0] == '/' && path[2] == ':') path = path.substr(1);
            #endif

            auto pm = ProjectManager::get_singleton();
            auto su = pm->getUnit(path);
            if (!waitUntilCurrent(su)) { return result; }
            
            std::lock_guard<std::mutex> lock(su->unitMutex);

            // We only format if we have a valid AST!
            if (su->ast) {
                // 1. Convert LSP options to our struct
                FormattingOptions opts;
                opts.tabSize = params.options.tabSize;
                opts.insertSpaces = params.options.insertSpaces;

                // 2. Run the formatter
                FormatterVisitor formatter(opts);
                su->ast->accept(formatter);
                
                std::string formatted_code = formatter.getFormattedCode();

                // 3. Count original lines to create a full document replacement range
                int lastLine = 0;
                for (char c : su->source_code) {
                    if (c == '\n') lastLine++;
                }

                // 4. Return a single edit that replaces the entire file content
                result.push_back(lsp::TextEdit{
                    .range = lsp::Range{
                        .start = {0, 0},
                        .end = {(unsigned)lastLine + 1, 0}
                    },
                    .newText = formatted_code
                });
            }
            
            return result;
        }
    );

    // --- FEATURE: WORKSPACE SYMBOL ---
    handler.add<lsp::requests::Workspace_Symbol>(
        [this](lsp::requests::Workspace_Symbol::Params&& params) -> lsp::requests::Workspace_Symbol::Result
        {
            std::vector<lsp::SymbolInformation> result;
            std::string query = params.query;
            if (query.empty()) return result;

            std::string lower_query = query;
            std::transform(lower_query.begin(), lower_query.end(), lower_query.begin(), ::tolower);

            auto pm = ProjectManager::get_singleton();

            for (const auto& [path, unit] : pm->getUnitsSnapshot()) 
            {
                if (!waitUntilCurrent(unit)) continue;
                std::lock_guard<std::mutex> lock(unit->unitMutex);
                if (!unit->symbols) continue;

                // Grab all symbols. We use 99999 to get everything in the file scope.
                std::vector<Symbol> file_symbols = unit->symbols->getVisibleSymbolsAt(99999);

                for (const auto& sym : file_symbols) 
                {
                    // Skip Built-ins (we only want user-defined symbols)
                    if (sym.category == SymbolType::Builtin) continue;

                    // Only yield the symbol if it was actually defined in THIS file
                    std::string origin_path = sym.source_path.empty() ? path : sym.source_path;
                    if (origin_path != path) continue;

                    std::string lower_name = sym.name;
                    std::transform(lower_name.begin(), lower_name.end(), lower_name.begin(), ::tolower);

                    if (lower_name.find(lower_query) != std::string::npos) 
                    {
                        lsp::SymbolInformation info;
                        info.name = sym.name;

                        if (sym.category == SymbolType::Function) {
                            info.kind = lsp::SymbolKind::Function;
                        } else if (sym.category == SymbolType::Struct) {
                            info.kind = lsp::SymbolKind::Struct;
                        } else if (sym.category == SymbolType::Uniform || sym.mutability == Mutability::ReadOnly) {
                            info.kind = lsp::SymbolKind::Constant;
                        } else {
                            info.kind = lsp::SymbolKind::Variable;
                        }

                        info.location.uri = lsp::DocumentUri::fromPath(path);
                        info.location.range.start = lsp::Position{(unsigned)sym.definition.startLine, (unsigned)sym.definition.startCol};
                        
                        unsigned endCol = sym.definition.endCol > 0 ? sym.definition.endCol : sym.definition.startCol + sym.name.length();
                        info.location.range.end = lsp::Position{(unsigned)sym.definition.startLine, endCol};

                        result.push_back(info);
                    }
                }
            }
            return result;
        }
    );

    // --- FEATURE: CALL HIERARCHY PREPARE ---
    handler.add<lsp::requests::TextDocument_PrepareCallHierarchy>(
        [this](lsp::requests::TextDocument_PrepareCallHierarchy::Params&& params) -> lsp::requests::TextDocument_PrepareCallHierarchy::Result
        {
            std::vector<lsp::CallHierarchyItem> result;
            
            std::string path = std::string(params.textDocument.uri.path());
            #ifdef _WIN32
            if (path.size() > 2 && path[0] == '/' && path[2] == ':') path = path.substr(1);
            #endif

            auto pm = ProjectManager::get_singleton();
            auto su = pm->getUnit(path);
            if (!waitUntilCurrent(su)) { return result; }

            std::lock_guard<std::mutex> lock(su->unitMutex);
            if (!su->ast || !su->symbols) return result;

            NodeFinderVisitor finder(params.position.line, params.position.character);
            su->ast->accept(finder);

            std::string search_name = "";
            if (auto func = dynamic_cast<const FunctionNode*>(finder.deepestNode)) {
                search_name = func->name;
            } else if (auto call = dynamic_cast<const FunctionCallNode*>(finder.deepestNode)) {
                search_name = call->functionName;
            } else if (auto id = dynamic_cast<const IdentifierNode*>(finder.deepestNode)) {
                search_name = id->name;
            }

            // If we found a name, look it up in the symbol table
            if (!search_name.empty()) {
                const Symbol* sym = su->symbols->lookupAt(search_name, 99999);
                
                // We only care about Functions for Call Hierarchy
                if (sym && sym->category == SymbolType::Function && sym->definition.startLine >= 0) {
                    
                    std::string origin_path = sym->source_path.empty() ? path : sym->source_path;

                    lsp::CallHierarchyItem item;
                    item.name = sym->name;
                    item.kind = lsp::SymbolKind::Function;
                    item.detail = sym->returnType ? sym->returnType->toString() : "void";
                    item.uri = lsp::DocumentUri::fromPath(origin_path);
                    
                    item.range = lsp::Range{
                        .start = {(unsigned)sym->definition.startLine, (unsigned)sym->definition.startCol},
                        .end   = {(unsigned)sym->definition.endLine, (unsigned)sym->definition.endCol}
                    };
                    item.selectionRange = item.range;

                    result.push_back(item);
                }
            }

            return result;
        }
    );

    // --- FEATURE: INCOMING CALLS ---
    handler.add<lsp::requests::CallHierarchy_IncomingCalls>(
        [this](lsp::requests::CallHierarchy_IncomingCalls::Params&& params) -> lsp::requests::CallHierarchy_IncomingCalls::Result
        {
            std::vector<lsp::CallHierarchyIncomingCall> result;
            auto pm = ProjectManager::get_singleton();
            
            // 1. Get the files that use this function (plus the origin file)
            std::string origin_path = std::string(params.item.uri.path());
            #ifdef _WIN32
            if (origin_path.size() > 2 && origin_path[0] == '/' && origin_path[2] == ':') origin_path = origin_path.substr(1);
            #endif

            std::vector<std::string> affected_files = pm->getDependentFiles(origin_path);
            affected_files.push_back(origin_path);

            for (const std::string& target_path : affected_files) 
            {
                auto target_unit = pm->getUnit(target_path);
                if (!waitUntilCurrent(target_unit)) continue;
                std::lock_guard<std::mutex> lock(target_unit->unitMutex);
                if (!target_unit->symbols || !target_unit->ast) continue;

                const Symbol* target_sym = target_unit->symbols->lookupAt(params.item.name, 99999);
                if (!target_sym) continue;

                // We need to group references by the function that contains them
                std::unordered_map<std::string, lsp::CallHierarchyIncomingCall> calls_by_caller;

                for (const auto& usage : target_sym->references) {
                    
                    EnclosingFunctionVisitor env_finder(usage.startLine);
                    target_unit->ast->accept(env_finder);

                    if (env_finder.enclosingFunc) {
                        std::string caller_name = env_finder.enclosingFunc->name;

                        // If we haven't seen this caller yet, create the Item
                        if (calls_by_caller.find(caller_name) == calls_by_caller.end()) {
                            lsp::CallHierarchyItem caller_item;
                            caller_item.name = caller_name;
                            caller_item.kind = lsp::SymbolKind::Function;
                            caller_item.uri = lsp::DocumentUri::fromPath(target_path);
                            caller_item.range = lsp::Range{
                                .start = {(unsigned)env_finder.enclosingFunc->range.startLine, (unsigned)env_finder.enclosingFunc->range.startCol},
                                .end   = {(unsigned)env_finder.enclosingFunc->range.endLine, (unsigned)env_finder.enclosingFunc->range.endCol}
                            };
                            caller_item.selectionRange = caller_item.range;

                            calls_by_caller[caller_name] = lsp::CallHierarchyIncomingCall{
                                .from = caller_item,
                                .fromRanges = {}
                            };
                        }

                        // Add the specific range where the call occurred
                        calls_by_caller[caller_name].fromRanges.push_back(lsp::Range{
                            .start = {(unsigned)usage.startLine, (unsigned)usage.startCol},
                            .end   = {(unsigned)usage.startLine, (unsigned)usage.endCol}
                        });
                    }
                }

                for (const auto& [_, call_obj] : calls_by_caller) {
                    result.push_back(call_obj);
                }
            }

            return result;
        }
    );

    // --- FEATURE: OUTGOING CALLS ---
    handler.add<lsp::requests::CallHierarchy_OutgoingCalls>(
        [this](lsp::requests::CallHierarchy_OutgoingCalls::Params&& params) -> lsp::requests::CallHierarchy_OutgoingCalls::Result
        {
            std::vector<lsp::CallHierarchyOutgoingCall> result;
            
            std::string path = std::string(params.item.uri.path());
            #ifdef _WIN32
            if (path.size() > 2 && path[0] == '/' && path[2] == ':') path = path.substr(1);
            #endif

            auto pm = ProjectManager::get_singleton();
            auto su = pm->getUnit(path);
            if (!waitUntilCurrent(su)) { return result; }

            std::lock_guard<std::mutex> lock(su->unitMutex);
            if (!su->ast || !su->symbols) return result;

            EnclosingFunctionVisitor env_finder(params.item.range.start.line);
            su->ast->accept(env_finder);

            if (!env_finder.enclosingFunc || !env_finder.enclosingFunc->body) {
                return result; 
            }

            OutgoingCallVisitor call_scanner;
            env_finder.enclosingFunc->body->accept(call_scanner);

            std::unordered_map<std::string, lsp::CallHierarchyOutgoingCall> outgoing_calls;

            for (const FunctionCallNode* call : call_scanner.calledFunctions) {
                
                const Symbol* called_sym = su->symbols->lookupAt(call->functionName, 99999);
                if (!called_sym || called_sym->definition.startLine < 0) continue;

                std::string target_path = called_sym->source_path.empty() ? path : called_sym->source_path;

                if (outgoing_calls.find(call->functionName) == outgoing_calls.end()) {
                    
                    lsp::CallHierarchyItem called_item;
                    called_item.name = called_sym->name;
                    called_item.kind = lsp::SymbolKind::Function;
                    called_item.uri = lsp::DocumentUri::fromPath(target_path);
                    called_item.range = lsp::Range{
                        .start = {(unsigned)called_sym->definition.startLine, (unsigned)called_sym->definition.startCol},
                        .end   = {(unsigned)called_sym->definition.endLine, (unsigned)called_sym->definition.endCol}
                    };
                    called_item.selectionRange = called_item.range;

                    outgoing_calls[call->functionName] = lsp::CallHierarchyOutgoingCall{
                        .to = called_item,
                        .fromRanges = {}
                    };
                }

                // Add the specific range where the call was made inside THIS function
                outgoing_calls[call->functionName].fromRanges.push_back(lsp::Range{
                    .start = {(unsigned)call->range.startLine, (unsigned)call->range.startCol},
                    .end   = {(unsigned)call->range.endLine, (unsigned)call->range.endCol}
                });
            }

            for (const auto& [_, call_obj] : outgoing_calls) {
                result.push_back(call_obj);
            }

            return result;
        }
    );

    // --- FEATURE: CODE ACTIONS (QUICK FIXES) ---
    handler.add<lsp::requests::TextDocument_CodeAction>(
        [this](lsp::requests::TextDocument_CodeAction::Params&& params) -> lsp::requests::TextDocument_CodeAction::Result
        {
            std::string path = std::string(params.textDocument.uri.path());
            #ifdef _WIN32
            if (path.size() > 2 && path[0] == '/' && path[2] == ':') path = path.substr(1);
            #endif

            auto pm = ProjectManager::get_singleton();
            auto su = pm->getUnit(path);
            if (!waitUntilCurrent(su)) { return {}; }

            // Lock the unit so the compiler thread doesn't modify the AST while we read it
            std::lock_guard<std::mutex> lock(su->unitMutex);

            CodeActionContext context {
                .params = params,
                .ast = su->ast,
                .symbols = su->symbols,
                .source_code = su->source_code,
                .file_path = path
            };

            return CodeActionHandler::getActions(context);
        }
    );

    // --- LIFECYCLE: SHUTDOWN/EXIT ---
    handler.add<lsp::requests::Shutdown>([]() { return nullptr; });
    handler.add<lsp::notifications::Exit>([]() { exit(0); });
}

void gdshader_lsp::GdShaderServer::compileAndPublish(const lsp::DocumentUri& uri, const std::string &code, std::uint64_t version)
{
    std::string path = std::string(uri.path());
    #ifdef _WIN32
    if (path.size() > 2 && path[0] == '/' && path[2] == ':') path = path.substr(1);
    #endif

    auto pm = ProjectManager::get_singleton();

    auto su = pm->getUnit(path);

    Lexer lexer(code);
    Parser parser(lexer, path);
    
    auto ast = parser.parse();
    auto errors = parser.getDiagnostics();

    su->defines = parser.getDefines();

    SemanticAnalyzer analyzer;
    analyzer.setFilePath(path);

    if (ast) {
        auto result = analyzer.analyze(ast.get());
        
        su->unitMutex.lock();

        su->ast = std::move(ast);
        su->symbols = std::make_shared<SymbolTable>(std::move(result.symbols));
        su->types   = std::move(result.types);
        su->tokens = result.tokens;
        // Only mark the version as compiled once the AST is in place.
        su->compiledVersion = version;

        su->unitMutex.unlock();
        su->compiledCV.notify_all();

        auto semanticErrors = result.diagnostics;
        errors.insert(errors.end(), semanticErrors.begin(), semanticErrors.end());
    } else {
        // The file has parse errors (ast stays null). Still mark the version as
        // compiled so waiting readers can proceed instead of blocking forever.
        su->unitMutex.lock();
        su->compiledVersion = version;
        su->unitMutex.unlock();
        su->compiledCV.notify_all();
    }

    su->diagnostics = errors;

    // 3. Convert Diagnostics
    std::vector<lsp::Diagnostic> lspDiagnostics;
    for (const auto& err : errors) {

        lsp::DiagnosticSeverity severity;
        switch (err.level) {
            case DiagnosticLevel::Warning:
                severity = lsp::DiagnosticSeverity::Warning;
                break;
            case DiagnosticLevel::Information:
                severity = lsp::DiagnosticSeverity::Information;
                break;
            case DiagnosticLevel::Hint:
                severity = lsp::DiagnosticSeverity::Hint;
                break;
            case DiagnosticLevel::Error:
            default:
                severity = lsp::DiagnosticSeverity::Error;
                break;
        }

        lspDiagnostics.push_back(lsp::Diagnostic{
            .range = lsp::Range{
                .start = lsp::Position{(unsigned)err.range.startLine, (unsigned)err.range.startCol},
                .end   = lsp::Position{(unsigned)err.range.endLine, (unsigned)(err.range.endCol)}
            },
            .message = err.message,
            .severity = severity,
            .code = err.code,
            .source = err.source
        });
    }

    // 4. Send to Editor
    lsp::notifications::TextDocument_PublishDiagnostics::Params params;

    params.uri = uri;     
    params.diagnostics = lspDiagnostics;

    handler.sendNotification<lsp::notifications::TextDocument_PublishDiagnostics>(std::move(params));
}

//////////////////////////////////////////////////
// Thread loop
//////////////////////////////////////////////////

bool GdShaderServer::waitUntilCurrent(const std::shared_ptr<ShaderUnit>& su)
{
    std::unique_lock<std::mutex> lock(su->unitMutex);

    while (su->compiledVersion < su->contentVersion) {
        if (!running) return false;

        // Ask the background thread to build this file now, without the debounce delay.
        {
            std::lock_guard<std::mutex> dl(debounceMutex);
            forceCompile.insert(su->path);
        }
        compileWakeCV.notify_all();

        // Release unitMutex while waiting so the compiler thread can publish.
        su->compiledCV.wait(lock);
    }

    // The unique_lock releases unitMutex when this function returns.
    // Handlers lock the unit again with their own guard before reading.
    return running;
}

void GdShaderServer::compilerLoop() 
{
    while (running) {

        // Wake early on a forced compile request, otherwise poll every 50ms.
        {
            std::unique_lock<std::mutex> lock(compileWakeMutex);
            compileWakeCV.wait_for(lock, std::chrono::milliseconds(50));
        }

        std::vector<std::string> toCompile;
        auto now = std::chrono::steady_clock::now();

        {
            std::lock_guard<std::mutex> lock(debounceMutex);

            // 1. Files whose readers are blocked waiting on their fresh AST:
            //    build them now, ignoring the debounce window.
            for (const auto& path : forceCompile) {
                toCompile.push_back(path);
                dirtyFiles.erase(path);
            }
            forceCompile.clear();

            // 2. Files that have "settled" (no keystrokes for > 250ms).
            for (auto it = dirtyFiles.begin(); it != dirtyFiles.end(); ) 
            {
                if (now - it->second > std::chrono::milliseconds(250)) 
                {
                    toCompile.push_back(it->first);
                    it = dirtyFiles.erase(it); // Remove from dirty list
                } else {
                    ++it;
                }
            }
        }
        
        for (const auto& uri_str : toCompile) 
        {
            auto pm = ProjectManager::get_singleton();            
            auto unit = pm->getUnit(uri_str);

            // Snapshot text and version together so compiledVersion stays consistent
            // even if a new didChange arrives while we are parsing.
            std::string source;
            std::uint64_t version = 0;
            {
                std::lock_guard<std::mutex> lock(unit->unitMutex);
                source  = unit->source_code;
                version = unit->contentVersion;
            }

            SPDLOG_DEBUG("Compiling file at path '{}'.", uri_str.c_str());
            compileAndPublish(lsp::DocumentUri::fromPath(uri_str), source, version);
        }
    }
}


//////////////////////////////////////////////////
// Helper
//////////////////////////////////////////////////

size_t gdshader_lsp::GdShaderServer::positionToOffset(const std::string& text, int line, int character) 
{
    size_t offset = 0;
    int currentLine = 0;

    while (offset < text.length() && currentLine < line) {
        if (text[offset] == '\n') {
            currentLine++;
        }
        offset++;
    }
    offset += character;
    
    return std::min(offset, text.length()); // Clamp just in case
}

void gdshader_lsp::GdShaderServer::collectFoldingRanges(const ASTNode* node, std::vector<lsp::FoldingRange>& ranges) 
{
    if (!node) return;

    // 1. BlockNode
    if (auto block = dynamic_cast<const BlockNode*>(node)) {
        if (block->range.endLine > block->range.startLine) {
            lsp::FoldingRange fr;
            fr.startLine = block->range.startLine;
            fr.startCharacter = block->range.startCol;
            fr.endLine = block->range.endLine;
            fr.endCharacter = block->range.endCol;
            fr.kind = lsp::FoldingRangeKind::Region;
            ranges.push_back(fr);
        }
        
        for (const auto& stmt : block->statements) {
            collectFoldingRanges(stmt.get(), ranges);
        }
    }
    // 2. StructNode (struct MyStruct { ... };)
    else if (auto str = dynamic_cast<const StructNode*>(node)) {
        if (str->range.endLine > str->range.startLine) {
            lsp::FoldingRange fr;
            fr.startLine = str->range.startLine;
            fr.startCharacter = str->range.startCol;
            fr.endLine = str->range.endLine;
            fr.endCharacter = str->range.endCol;
            fr.kind = lsp::FoldingRangeKind::Region;
            ranges.push_back(fr);
        }
        // Struct members are leaves, no recursion needed inside them
    }
    // 3. SwitchNode (switch (...) { ... })
    //    Our AST stores cases directly, so we fold the switch statement itself.
    else if (auto sw = dynamic_cast<const SwitchNode*>(node)) {
        if (sw->range.endLine > sw->range.startLine) {
            lsp::FoldingRange fr;
            fr.startLine = sw->range.startLine;
            fr.startCharacter = sw->range.startCol;
            fr.endLine = sw->range.endLine;
            fr.endCharacter = sw->range.endCol;
            fr.kind = lsp::FoldingRangeKind::Region;
            ranges.push_back(fr);
        }
        for (const auto& c : sw->cases) {
            collectFoldingRanges(c.get(), ranges);
        }
    }
    // 4. CaseNode (case X: ... break;)
    else if (auto c = dynamic_cast<const CaseNode*>(node)) {
        if (c->range.endLine > c->range.startLine) {
            lsp::FoldingRange fr;
            fr.startLine = c->range.startLine;
            fr.startCharacter = c->range.startCol;
            fr.endLine = c->range.endLine;
            fr.endCharacter = c->range.endCol;
            fr.kind = lsp::FoldingRangeKind::Region;
            ranges.push_back(fr);
        }
        for (const auto& stmt : c->statements) {
            collectFoldingRanges(stmt.get(), ranges);
        }
    }
    // 5. Recursion Boilerplate (Traverse children to find nested blocks)
    else if (auto prog = dynamic_cast<const ProgramNode*>(node)) {
        for (const auto& n : prog->nodes) collectFoldingRanges(n.get(), ranges);
    }
    else if (auto func = dynamic_cast<const FunctionNode*>(node)) {
        if (func->body) collectFoldingRanges(func->body.get(), ranges);
    }
    else if (auto ifNode = dynamic_cast<const IfNode*>(node)) {
        if (ifNode->thenBranch) collectFoldingRanges(ifNode->thenBranch.get(), ranges);
        if (ifNode->elseBranch) collectFoldingRanges(ifNode->elseBranch.get(), ranges);
    }
    else if (auto forNode = dynamic_cast<const ForNode*>(node)) {
        if (forNode->body) collectFoldingRanges(forNode->body.get(), ranges);
    }
    else if (auto whileNode = dynamic_cast<const WhileNode*>(node)) {
        if (whileNode->body) collectFoldingRanges(whileNode->body.get(), ranges);
    }
    else if (auto doNode = dynamic_cast<const DoWhileNode*>(node)) {
        if (doNode->body) collectFoldingRanges(doNode->body.get(), ranges);
    }
}

std::string gdshader_lsp::GdShaderServer::getLine(const std::string &source, int targetLine)
{
    if (source.empty()) return "";

    size_t start = 0;
    size_t end = source.find('\n');
    int currentLine = 0;

    // Iterate until we find the start of our target line
    while (end != std::string::npos && currentLine < targetLine) {
        start = end + 1;
        end = source.find('\n', start);
        currentLine++;
    }

    // If we reached EOF before the line index, return empty
    if (currentLine != targetLine) return "";

    // Extract the line
    size_t count = (end == std::string::npos) ? std::string::npos : (end - start);
    std::string line = source.substr(start, count);

    // Trim carriage return '\r' if present (Windows line endings)
    if (!line.empty() && line.back() == '\r') {
        line.pop_back();
    }

    return line;
}

lsp::DocumentSymbol GdShaderServer::createSymbol(const std::string& name, lsp::SymbolKind kind, int line, const std::string& detail, const std::vector<lsp::DocumentSymbol>& children) 
{
    lsp::DocumentSymbol sym;
    sym.name = name;
    sym.kind = kind;
    sym.detail = detail;

    int lspLine = line;

    sym.range = lsp::Range{
        .start = lsp::Position{(unsigned)lspLine, 0},
        .end = lsp::Position{(unsigned)lspLine, 0}
    };
    sym.selectionRange = sym.range;
    
    sym.children = children;
    return sym;
}

std::vector<lsp::DocumentSymbol> GdShaderServer::getDocumentSymbols(const ASTNode* node) 
{
    std::vector<lsp::DocumentSymbol> symbols;
    if (!node) return symbols;

    // 1. PROGRAM ROOT
    if (auto p = dynamic_cast<const ProgramNode*>(node)) {
        for (const auto& child : p->nodes) {
            auto childSyms = getDocumentSymbols(child.get());
            symbols.insert(symbols.end(), childSyms.begin(), childSyms.end());
        }
    }
    // 2. FUNCTIONS
    else if (auto f = dynamic_cast<const FunctionNode*>(node)) {
        std::vector<lsp::DocumentSymbol> children;
        
        // Add Arguments
        for (const auto& arg : f->parameters) {
            children.push_back(createSymbol(arg->name, lsp::SymbolKind::Variable, f->range.startLine, arg->type->toString(), {}));
        }
        
        // Add Local Variables (Recurse into body)
        if (f->body) {
            auto bodySyms = getDocumentSymbols(f->body.get());
            children.insert(children.end(), bodySyms.begin(), bodySyms.end());
        }
        
        symbols.push_back(createSymbol(f->name, lsp::SymbolKind::Function, f->range.startLine, f->returnType->toString(), children));
    }
    // 3. STRUCTS
    else if (auto s = dynamic_cast<const StructNode*>(node)) {
        std::vector<lsp::DocumentSymbol> members;
        for (const auto& m : s->members) {
            members.push_back(createSymbol(m->name, lsp::SymbolKind::Field, s->range.startLine, m->type->toString(), {}));
        }
        symbols.push_back(createSymbol(s->name, lsp::SymbolKind::Struct, s->range.startLine, "", members));
    }
    // 4. UNIFORMS
    else if (auto u = dynamic_cast<const UniformNode*>(node)) {
        symbols.push_back(createSymbol(u->name, lsp::SymbolKind::Constant, u->range.startLine, u->type->toString(), {}));
    }
    // 5. VARYINGS
    else if (auto v = dynamic_cast<const VaryingNode*>(node)) {
        symbols.push_back(createSymbol(v->name, lsp::SymbolKind::Variable, v->range.startLine, v->type->toString(), {}));
    }
    // 6. CONSTS
    else if (auto c = dynamic_cast<const ConstNode*>(node)) {
        symbols.push_back(createSymbol(c->name, lsp::SymbolKind::Constant, c->range.startLine, c->type->toString(), {}));
    }
    // 7. BLOCKS (Pass-through to find locals)
    else if (auto b = dynamic_cast<const BlockNode*>(node)) {
        for (const auto& stmt : b->statements) {
            auto stmtSyms = getDocumentSymbols(stmt.get());
            symbols.insert(symbols.end(), stmtSyms.begin(), stmtSyms.end());
        }
    }
    // 8. LOCAL VARIABLES
    else if (auto v = dynamic_cast<const VariableDeclNode*>(node)) {
        symbols.push_back(createSymbol(v->name, lsp::SymbolKind::Variable, v->range.startLine, v->type->toString(), {}));
    }

    // Note: We intentionally skip If/While/For nodes here to keep the Outline clean.
    // If you want to show variables declared inside 'if' blocks, add handlers for them here.

    return symbols;
}
