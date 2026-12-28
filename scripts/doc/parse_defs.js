#!/usr/bin/env node

const fs = require('fs');
const path = require('path');
const posix = path.posix;
const { toCamelCase, get_full_src_path, align, get_doc_path } = require('./utils');

// Branch or tag used in generated GitHub source links. Defaults to `dev` for
// local invocations; release workflows set this to the release tag (e.g. `v1.1.25`)
// so that documentation links point to the exact code revision of the release.
const GITHUB_REF = process.env.DOCS_GITHUB_REF || 'dev';
const GITHUB_BLOB_BASE = `https://github.com/corpus-core/colibri-stateless/blob/${GITHUB_REF}`;

function add_section(line, sections) {
    const regex = /\/\/ (\:+) (.*)/g;
    const m = regex.exec(line);
    let section = sections.at(-1)
    if (section && section.open) {
        if (m)
            section.open = false
        else {
            if (line.startsWith('//')) {
                section.content.push(line.substring(3))
                return true
            }
            section.open = false
            return false
        }
    }

    if (m) {
        const section = {
            title: m[2],
            level: m[1].length,
            content: [],
            children: [],
            open: true,
            types: [],
            rpcs: [],
            chains: [],
            chain_docs_pending: [],
            parent_title: null,
            path: null,
        }
        for (let i = sections.length - 1; i >= 0; i--) {
            if (sections[i].level < section.level) {
                section.parent_title = sections[i].title
                sections[i].children.push(section)
                break
            }
        }

        sections.push(section)
        return true
    }
    return false
}

// Named byte-list symbols. The generated class prints the capacity, which the
// C identifier (`ssz_bytes_list`, `ssz_bytes_1gib`) does not.
const BYTE_LIST_LIMIT = {
    ssz_bytes_list: '262144',
    ssz_bytes_1gib: '1073741824',
    ssz_transactions_bytes: '1073741824',
    ssz_string_def: '262144',
    ssz_json_def: '262144',
}

function element_type_name(symbol) {
    const limit = BYTE_LIST_LIMIT[symbol]
    return limit ? `ByteList[${limit}]` : toCamelCase(symbol)
}

function get_typename(type, args) {
    args = args.filter(_ => _ && _ != 'undefined')
    switch (type) {
        case "OptMask":
            return 'Uint' + (parseInt(args[0]) * 8)
        case "Union": {
            let n = toCamelCase(args[0])
            if (!n.endsWith('Union')) n += 'Union'
            return n
        }
        case "Bytes":
            return 'ByteList[' + args[0] + ']'
        case "List":
            return 'List [' + element_type_name(args[0]) + ', ' + args[1] + ']'
        case "Vector":
            return 'Vector [' + toCamelCase(args[0]) + ', ' + args[1] + ']'
        case "ProgList":
            return 'ProgList [' + element_type_name(args[0]) + ']'
        case "ProgBytes":
            return 'ProgBytes'
        case "ByteVector":
            return 'ByteVector [' + args[0] + ']'
        case "BitList":
            return 'BitList [' + args[0] + ']'
        case "BitVector":
            return 'BitVector [' + args[0] + ']'
        case "Container":
            return toCamelCase(args[0])
        default:
            return type + (args.length ? `[${args.join()}]` : '')
    }
}

function extractChainFromPath(filePath) {
    // Normalisiere den Pfad und teile ihn in Segmente auf
    const pathSegments = filePath.replace(/\\/g, '/').split('/');

    // Finde den Index von 'chains'
    const chainsIndex = pathSegments.indexOf('chains');

    // Wenn 'chains' gefunden wurde und es ein nächstes Segment gibt, verwende das als Chain
    if (chainsIndex !== -1 && chainsIndex + 1 < pathSegments.length) {
        return pathSegments[chainsIndex + 1];
    }

    // Fallback zu 'eth' wenn kein Chain im Pfad gefunden wird
    return 'eth';
}

function add_rpc(file, line, sections, comment) {
    let section = sections.at(-1)
    if (!section) return false
    if (line.includes('proofable_methods[] = ')) section.rpc_state = 'proofable';
    if (line.includes('local_methods[] = ')) section.rpc_state = 'local';
    if (line.includes('not_verifieable_yet_methods[] = ')) section.rpc_state = 'not_verifieable';
    if (line.includes('RPC_METHOD')) {
        const chain = extractChainFromPath(file);
        const args = line.split('(')[1].split(')')[0].split(',').map(arg => arg.trim());
        const method = args[0].replace(/["']/g, '');
        const data_type = args[1] == 'Void' ? '' : args[1];
        const proof_type = args[2] == 'Void' ? '' : args[2];
        section.rpcs.push({
            chain,
            method,
            data_type,
            proof_type,
            comment,
            status: section.rpc_state,
        });
        return true
    }
    return false

}

// `case ID: CHAIN_DOC("Name", "comment")`, also when a formatter puts
// `CHAIN_DOC` on the following line. The case label stays in the source
// because MSVC rejects a macro argument as a case constant. The following
// `return C4_CHAIN_TYPE_*` is the chain family for every doc entry since the
// previous return. The numeric id is resolved from chains.h / chains.c and
// the prover from chain_defaults/chains.json.
function push_chain_doc(section, idSymbol, name, comment) {
    const entry = {
        id_symbol: idSymbol,
        name,
        comment,
        chain_type: null,
    }
    section.chains.push(entry)
    section.chain_docs_pending.push(entry)
    section.pending_case_symbol = null
}

function add_chain_doc(line, sections) {
    let section = sections.at(-1)
    if (!section) return false
    if (!section.chains) section.chains = []
    if (!section.chain_docs_pending) section.chain_docs_pending = []

    if (!line.includes('#define')) {
        const sameLine = line.match(/case\s+([A-Za-z_][A-Za-z0-9_]*)\s*:\s*CHAIN_DOC\(\s*"([^"]*)"\s*,\s*"([^"]*)"\s*\)/)
        if (sameLine) {
            push_chain_doc(section, sameLine[1], sameLine[2], sameLine[3])
            return true
        }
        const docOnly = line.match(/CHAIN_DOC\(\s*"([^"]*)"\s*,\s*"([^"]*)"\s*\)/)
        if (docOnly) {
            if (!section.pending_case_symbol)
                throw new Error('CHAIN_DOC is not attached to a case label: ' + line.trim())
            push_chain_doc(section, section.pending_case_symbol, docOnly[1], docOnly[2])
            return true
        }
        const caseOnly = line.match(/case\s+([A-Za-z_][A-Za-z0-9_]*)\s*:/)
        if (caseOnly) section.pending_case_symbol = caseOnly[1]
    }

    const returned = line.match(/return\s+(C4_CHAIN_TYPE_[A-Z0-9_]+)\s*;/)
    if (returned && section.chain_docs_pending.length) {
        for (const entry of section.chain_docs_pending) entry.chain_type = returned[1]
        section.chain_docs_pending = []
        section.pending_case_symbol = null
        return true
    }
    return false
}

// Strip function-annotation macros (`NONNULL`, `NONNULL_FOR(...)`,
// `RETURNS_NONNULL`) from a C declaration. Used by both the name extractor and
// the code block rendered on the generated page so the two stay in sync.
function strip_attributes(statement) {
    return statement
        .replace(/NONNULL_FOR\s*\([^)]*\)/g, '')
        .replace(/\bNONNULL\b/g, '')
        .replace(/\bRETURNS_NONNULL\b/g, '')
}

// Extract the documented symbol's name from a (possibly multi-line) C declaration.
// Supported shapes, tried in order:
//   1. `#define NAME(args)` or `#define NAME value` -> NAME
//   2. `typedef <ret> (*NAME)(args);` -> NAME (function pointer typedef).
//      Only matches when no `{` appears between `typedef` and `(*NAME)`, so
//      struct bodies that contain function-pointer *fields* fall through to
//      rule 4 and return the struct's typedef name instead.
//   3. `<storage>* NAME(args)...` -> NAME (regular function or variable with `(`)
//   4. `typedef struct { ... } NAME;` or `typedef <...> NAME;` -> NAME
//      (identifier before the trailing `;`).
//   5. `<decl> NAME;` -> NAME (last identifier before trailing `;`).
// Returns null if no name could be extracted.
function extract_symbol_name(statement) {
    // Strip inline documentation comments first. `///< ... (heap-owned)` on a
    // struct field would otherwise contribute a spurious `(` and make rule 3
    // pick the last word of the comment (e.g. "name") instead of the real
    // identifier that follows after the struct body.
    const stripped = statement
        .replace(/\/\*[\s\S]*?\*\//g, '')
        .split('\n')
        .map(l => l.replace(/\/\/.*$/, ''))
        .join('\n')

    // Collapse to a single line for name extraction (ignore backslash line continuations).
    const flat = strip_attributes(stripped).replace(/\\\s*\n/g, ' ').replace(/\s+/g, ' ').trim()

    // 1. #define MACRO or #define MACRO(args)
    const define_match = flat.match(/^#\s*define\s+([A-Za-z_]\w*)/)
    if (define_match) return define_match[1]

    // 2+4. Any `typedef` is resolved purely on the typedef shape, independently
    //      of rule 3, so that a struct body containing function-pointer fields
    //      (`typedef struct { void (*cb)(...); } T;`) never collapses to a
    //      field name.
    if (/\btypedef\b/.test(flat)) {
        // 2. Function pointer typedef: `typedef <ret> (*NAME)(args);`. The
        //    `[^{;]*?` constraint ensures we are not inside a struct body.
        const fnptr_match = flat.match(/\btypedef\b[^{;]*?\(\s*\*\s*([A-Za-z_]\w*)\s*\)/)
        if (fnptr_match) return fnptr_match[1]
        // 4. Everything else (`typedef struct { ... } NAME;`, `typedef enum { ... } NAME;`,
        //    `typedef <alias> NAME;`): identifier immediately before the trailing `;`.
        const typedef_match = flat.match(/\btypedef\b[\s\S]*?([A-Za-z_]\w*)\s*;\s*$/)
        if (typedef_match) return typedef_match[1]
    }

    // 3. Regular function or variable with `(`. Take the identifier directly in front of the
    //    first `(`. Handles multi-line signatures like
    //      `void foo(a,\n         b);`
    //    because `flat` has the whole declaration on a single line.
    const paren_idx = flat.indexOf('(')
    if (paren_idx > 0) {
        const before = flat.substring(0, paren_idx).trim()
        const name_match = before.match(/([A-Za-z_]\w*)\s*$/)
        if (name_match) return name_match[1]
    }

    // 5. Plain declaration ending in `;` -> last identifier.
    const trailing_match = flat.replace(/;\s*$/, '').trim().match(/([A-Za-z_]\w*)\s*$/)
    if (trailing_match) return trailing_match[1]

    return null
}

function add_function_def(sections, line, doc_comment, file, line_number) {
    let section = sections.at(-1)
    if (!section) return

    const fn = extract_symbol_name(line)
    if (!fn) return

    // Strip NONNULL attributes from the displayed code block as well, so the rendered
    // signature stays readable.
    const display_statement = strip_attributes(line).trim()

    section.content.push('\n## ' + fn)
    const display_file = file.startsWith('../') ? file.substring(3) : file
    section.content.push(`[${display_file}](${GITHUB_BLOB_BASE}/src/${file}#L${line_number})`)
    section.content.push('')
    section.content.push(doc_comment.comment)
    section.content.push('')

    section.content.push('```c')
    section.content.push(display_statement)
    section.content.push('```')

    if (doc_comment.params && Object.keys(doc_comment.params).length > 0) {
        section.content.push('**Parameters**')
        section.content.push('')
        for (let param of Object.keys(doc_comment.params)) {
            section.content.push(`- **\`${param}\`** : ${doc_comment.params[param]}`)
        }
        section.content.push('')
    }

    if (doc_comment.returns) {
        section.content.push('**Returns**')
        section.content.push('')
        section.content.push(doc_comment.returns)
        section.content.push('')
    }
}

// Strip single-line `//` comments and trailing block comments from a C code line
// so that `{`, `}` and `;` inside comments do not confuse brace/semi tracking.
function strip_line_comments(line) {
    return line
        .replace(/\/\*[\s\S]*?\*\//g, '')  // inline /* ... */
        .replace(/\/\/.*$/, '')             // trailing //
}

function handle_doc_comment(line, doc_comment, sections, file, line_number) {
    const rawLine = line

    // ------ Inside the /** ... */ block ----------------------------------------
    if (doc_comment.open) {
        const trimmed = rawLine.trim()
        if (trimmed.startsWith('*/')) {
            doc_comment.open = false
            return true
        }
        if (trimmed.startsWith('*')) {
            // Drop the leading `*` plus optional single space.
            let text = trimmed.substring(1)
            if (text.startsWith(' ')) text = text.substring(1)
            // Also handle the `*  */` closing pattern so the comment is not left open.
            if (text.endsWith('*/')) {
                text = text.substring(0, text.length - 2).trimEnd()
                doc_comment.open = false
            }
            if (text.startsWith('@param')) {
                const parts = text.split(/\s+/)
                doc_comment.params[parts[1]] = parts.slice(2).join(' ')
            } else if (text.startsWith('@return')) {
                doc_comment.returns = text.split(/\s+/).slice(1).join(' ')
            } else {
                doc_comment.comment += '\n' + text
            }
            return true
        }
        // Unusual: line inside /** ... */ without a leading `*`. Keep it as prose.
        doc_comment.comment += '\n' + rawLine
        return true
    }

    // ------ After the comment, waiting for a declaration ----------------------
    const trimmed = rawLine.trim()

    // Still inside a macro continued with `\`: just collect until the first line
    // that does not end in `\`.
    if (doc_comment.in_macro) {
        doc_comment.statement += '\n' + rawLine
        if (!rawLine.replace(/\s+$/, '').endsWith('\\')) {
            add_function_def(sections, doc_comment.statement.trim(), doc_comment, file, line_number)
            return false
        }
        return true
    }

    // Skip preprocessor conditional blocks that sit between the comment and the
    // declaration (e.g. `#ifdef PROVER_TRACE ... #endif` before a `typedef struct`).
    // This skip is scoped to the *pre-declaration* phase only (nothing collected
    // into `statement` yet). Once a declaration has started, `#ifdef` lines are
    // included in the statement so brace tracking can still find a nested `{`
    // guarded by a preprocessor conditional.
    const pre_decl = !doc_comment.statement
    if (pre_decl) {
        if (/^#\s*(if|ifdef|ifndef)\b/.test(trimmed)) {
            doc_comment.ifdef_depth = (doc_comment.ifdef_depth || 0) + 1
            return true
        }
        if (/^#\s*endif\b/.test(trimmed)) {
            doc_comment.ifdef_depth = Math.max(0, (doc_comment.ifdef_depth || 1) - 1)
            return true
        }
        if (doc_comment.ifdef_depth > 0) return true
    }

    // Skip blank lines and `//` comments between the doc block and the declaration.
    if (!trimmed || trimmed.startsWith('//')) return true

    // Start / continue collecting the declaration.
    doc_comment.statement = (doc_comment.statement || '') + '\n' + rawLine
    const hasBackslashCont = rawLine.replace(/\s+$/, '').endsWith('\\')

    // `#define` macros end at the first line that does not continue with `\`.
    if (/^#\s*define\b/.test(trimmed)) {
        if (hasBackslashCont) {
            doc_comment.in_macro = true
            return true
        }
        add_function_def(sections, doc_comment.statement.trim(), doc_comment, file, line_number)
        return false
    }

    // Track brace depth so a declaration followed by a body is recognised as finished
    // when the outermost `}` closes, not at the first `;` inside the body.
    const codeOnly = strip_line_comments(rawLine)
    let depth = doc_comment.brace_depth || 0
    const prevDepth = depth
    for (const ch of codeOnly) {
        if (ch === '{') depth++
        else if (ch === '}') depth--
    }
    doc_comment.brace_depth = depth

    const hasSemi = codeOnly.includes(';')
    const returnedFromBody = prevDepth > 0 && depth === 0

    if (depth === 0 && (hasSemi || returnedFromBody)) {
        add_function_def(sections, doc_comment.statement.trim(), doc_comment, file, line_number)
        return false
    }

    return true
}
// String-literal macros from beacon_types.h, loaded once. Values include the quotes
// (`ETH_SSZ_NAME_EIP2935` -> `"eip2935"`) so the SSZ line matcher still sees a quoted name.
let string_defines = null

function load_string_defines() {
    if (string_defines) return string_defines
    const header = fs.readFileSync(get_full_src_path('chains/eth/ssz/beacon_types.h'), 'utf8')
    const defines = new Map()
    for (const raw of header.split('\n')) {
        const code = raw.split('//')[0]
        const match = code.match(/^\s*#define\s+([A-Za-z_][A-Za-z0-9_]*)\s+"((?:\\.|[^"\\])*)"/)
        if (match) defines.set(match[1], '"' + match[2] + '"')
    }
    string_defines = defines
    return string_defines
}

// Replace string-literal macros on a code line. Existing quoted strings are left untouched,
// and a shorter name cannot eat a longer one because the whole identifier is matched.
function expand_string_defines(line) {
    const defines = load_string_defines()
    if (!defines.size || !line) return line
    let out = ''
    for (let i = 0; i < line.length;) {
        if (line[i] === '"') {
            let j = i + 1
            while (j < line.length && line[j] !== '"') {
                if (line[j] === '\\' && j + 1 < line.length) j += 2
                else j++
            }
            if (j < line.length) j++
            out += line.slice(i, j)
            i = j
            continue
        }
        const id = /^[A-Za-z_][A-Za-z0-9_]*/.exec(line.slice(i))
        if (id) {
            out += defines.get(id[0]) || id[0]
            i += id[0].length
            continue
        }
        out += line[i]
        i++
    }
    return out
}

function parse_ssz_file(file) {
    const lines = fs.readFileSync(get_full_src_path(file), 'utf8').split('\n');
    for (let i = 0; i < lines.length; i++) {
        if (lines[i].startsWith('#include ')) {
            const include_file = lines[i].split('#include ')[1].trim()
            if (!include_file.endsWith('.md')) continue
            const include_lines = fs.readFileSync(get_full_src_path(include_file), 'utf8').split('\n')
            lines.splice(i, 1, ...include_lines)
            i += include_lines.length - 1
        }
    }

    let is_markdown = file.endsWith('.md')
    // Only extract `/** ... */` function docs from header files. In `.c` files those
    // blocks document internal helpers (e.g. `build_access_list`) that should not
    // appear on the public spec pages, and the parser used to attach them to the
    // nearest `// :` section.
    let is_header = file.endsWith('.h')
    let sections = []
    let def = { members: [] }
    let types = {}
    let comment = ''
    let doc_comment = null
    let line_number = 0

    for (let line of lines) {
        line_number++
        if (is_markdown) line = '// ' + line
        if (add_section(line, sections)) continue
        if (sections.length == 0) continue
        if (is_header && line.trim().startsWith('/**')) doc_comment = {
            open: true,
            params: {},
            returns: '',
            comment: '',
            statement: '',
        }
        else if (doc_comment) {
            if (handle_doc_comment(line, doc_comment, sections, file, line_number)) continue
            else doc_comment = null
        }
        // handle comments
        const splits = line.split('//')
        if (splits.length > 1) {
            line = splits[0]
            comment = ((comment || '') + '\n' + splits.slice(1).join('//')).trim()
        }
        if (add_chain_doc(line, sections) || add_rpc(file, line, sections, comment)) {
            comment = ''
            continue
        }

        // Expand string-literal macros before matching SSZ_…("name", …).
        // The trailing comment was split off above, so it is not rewritten.
        line = expand_string_defines(line)

        // handle type definitions
        let match = line.match(/const\s+ssz_def_t\s+(\w+)\[.*/);
        if (match) {
            let type_name = match[1]
            let union = type_name.endsWith('_UNION')
            type_name = toCamelCase(type_name)
            // ETH_FOO and ETH_FOO_UNION would otherwise both become EthFoo
            // after stripping `_UNION`, which makes union inlining recurse
            // infinitely. ETH_EL_PROOF_UNION becomes EthElProofUnion.
            if (union && !type_name.endsWith('Union')) type_name += 'Union'
            def = {
                file,
                type: type_name,
                is_union: union,
                line_number,
                comment,
                members: [],
            }
            types[type_name] = def
            const section = sections.at(-1)
            if (section) {
                section.types.splice(0, 0, def)
            }
            comment = ''
        }
        else if (line.trim().startsWith('SSZ_') && (match = line.trim().startsWith("SSZ_NONE") ? ['', 'NONE', '', ''] : line.match(/\s+SSZ_(\w+)\(\"(\w+)\"(.*?)\).*/))) {
            const [, type_string, name, args_string] = match
            const args = ('' + args_string).split(",").map(_ => _.trim()).filter(_ => _)
            const type = toCamelCase(type_string)
            if (type == 'OptMask' && !comment) comment = 'bitmask defining the properties shown in json'
            def.members.push({
                name,
                type,
                args,
                comment,
                file,
                line_number,
                type_name: get_typename(type, args)
            })
            comment = ''
        }
        else if (line.trim()) {
            // A substantive code line that is not a type / SSZ member definition.
            // Any `//` comment accumulated above belongs to a previous construct
            // (e.g. a helper function body) and must not be carried over to the
            // next `const ssz_def_t` or `SSZ_*` declaration -- otherwise the
            // generated type pages mix in prose from unrelated helpers.
            comment = ''
        }
    }
    return { types, sections: sections.filter(s => s.parent_title == null) }
}

function assign_path(section, parent_dir) {
    let name = section.title.replace(/[ \/]/g, '-').toLowerCase()
    if (section.children.length > 0)
        section.path = parent_dir + '/' + name + '/README.md'
    else
        section.path = parent_dir + '/' + name + '.md'

    for (let child of section.children)
        assign_path(child, parent_dir + '/' + name)
}

function add_sections(old_sections, new_sections) {
    for (let section of new_sections) {
        let found = old_sections.find(s => s.title == section.title)
        if (found) {
            add_sections(found.children, section.children)
            found.content = [...found.content, ...section.content]
            found.types = [...found.types, ...section.types]
            found.rpcs = [...found.rpcs, ...section.rpcs];
            found.chains = [...(found.chains || []), ...(section.chains || [])];
        }
        else
            old_sections.push(section)
    }
}
function doc_id(method) {
    // in eth_getLogs
    // out eth-get-logs

    return method
        .replace(/_/g, '-')  // Ersetze alle _ durch -
        .replace(/([a-z])([A-Z])/g, '$1-$2')  // Füge - zwischen lowercase und uppercase ein
        .toLowerCase();  // Konvertiere zu lowercase
}
function create_rpc_table(section, sections, rpc_docs) {
    section.children.forEach(child => create_rpc_table(child, sections, rpc_docs))
    if (!section.rpcs || section.rpcs.length == 0) return

    function html_link(type) {
        if (!type) return ''
        let prefix = ''
        let postfix = ''
        if (type.startsWith('List')) {
            prefix = 'List ['
            postfix = ']'
            type = type.substring(4)
        }

        return `${prefix}<a href="">${type}</a>${postfix}`
    }

    section.content.push('')
    section.content.push('<table>');
    section.content.push('  <thead>');
    section.content.push('    <tr>');
    section.content.push('      <th>Method</th>');
    section.content.push('      <th width="80" align="center">Status</th>');
    section.content.push('      <th>Data Type</th>');
    section.content.push('      <th>Proof Type</th>');
    section.content.push('    </tr>');
    section.content.push('  </thead>');
    section.content.push('  <tbody>');

    for (let rpc of section.rpcs) {
        const doc_url = rpc_docs[rpc.chain] || 'https://www.alchemy.com/docs/node/ethereum/ethereum-api-endpoints'
        let externalLink = `${doc_url}/${doc_id(rpc.method)}`
        // Colibri-specific RPC methods are documented in the same tree, so build a
        // relative link to their sub-page. Each consumer (the RPC overview table
        // vs. the "Used by" list on the proof's page) needs its own relative path.
        const colibriTarget = rpc.method.startsWith('colibri_')
            ? find_section_by_title(sections, rpc.method)
            : null
        const linkForTable = colibriTarget
            ? relative_md_link(section.path, colibriTarget.path)
            : externalLink
        // Internal (relative) links stay in the same tab; only the external Alchemy/etc.
        // targets open a new tab.
        const methodLinkAttrs = colibriTarget ? '' : ' target="_blank" rel="noopener noreferrer"'
        const methodLink = `<a href="${linkForTable}"${methodLinkAttrs}>${rpc.method}</a>`;
        const statusIcon = rpc.status == 'proofable' ? '✅' : (rpc.status == 'local' ? '🟢' : '❌');

        section.content.push('    <tr>');
        section.content.push(`      <td>${methodLink}</td>`);
        section.content.push(`      <td style="text-align: center;">${statusIcon}</td>`);
        section.content.push(`      <td>${html_link(rpc.data_type)}</td>`);
        section.content.push(`      <td>${html_link(rpc.proof_type)}</td>`);
        section.content.push('    </tr>');

        let s = find_section_for_type(sections, rpc.proof_type)
        if (s) {
            if (!s.content.length || !s.content.at(-1).startsWith('- '))
                s.content.push('\nThis Proof is used for the following RPC-Methods:\n')
            const linkForProofPage = colibriTarget
                ? relative_md_link(s.path, colibriTarget.path)
                : externalLink
            s.content.push(`- [${rpc.method}](${linkForProofPage}) ${rpc.comment}`.trim())
        }
    }

    section.content.push('  </tbody>');
    section.content.push('</table>');
    section.content.push('')
}

function find_section_for_type(sections, type) {
    if (!type) return null
    if (type.startsWith('List')) type = type.substring(4)
    if (type.startsWith('ProgList')) type = type.substring(8)
    for (let section of sections) {
        if (section.types.find(t => t.type == type)) return section
        const found = find_section_for_type(section.children, type)
        if (found) return found
    }
    return null
}

// Find a section by its title anywhere in the section tree. Used to resolve
// cross-page links (e.g. the colibri_* RPC methods that live in their own
// `colibri-rpc-methods/` sub-tree).
function find_section_by_title(sections, title) {
    if (!title) return null
    for (let section of sections) {
        if (section.title === title) return section
        const found = find_section_by_title(section.children, title)
        if (found) return found
    }
    return null
}

// Build a relative Markdown link between two section paths. Both arguments are
// of the form assigned by `assign_path` (e.g. `/ethereum/proofs/call-proof.md`).
// Returns the relative URL that can be dropped into a Markdown link next to a
// file at `fromPath`.
function relative_md_link(fromPath, toPath) {
    if (!fromPath || !toPath) return toPath || ''
    const fromDir = posix.dirname(fromPath)
    let rel = posix.relative(fromDir, toPath)
    if (!rel) rel = posix.basename(toPath)
    if (!rel.startsWith('.') && !rel.startsWith('/')) rel = './' + rel
    return rel
}

const CHAIN_TYPE_LABEL = {
    C4_CHAIN_TYPE_ETHEREUM: 'Ethereum',
    C4_CHAIN_TYPE_OP: 'OP-Stack',
    C4_CHAIN_TYPE_ARBITRUM: 'Arbitrum',
    C4_CHAIN_TYPE_EEZ: 'EEZ',
}

const CHAIN_TYPE_ORDER = [
    'C4_CHAIN_TYPE_ETHEREUM',
    'C4_CHAIN_TYPE_OP',
    'C4_CHAIN_TYPE_ARBITRUM',
    'C4_CHAIN_TYPE_EEZ',
]

function html_escape(value) {
    return String(value)
        .replace(/&/g, '&amp;')
        .replace(/</g, '&lt;')
        .replace(/>/g, '&gt;')
        .replace(/"/g, '&quot;')
}

function load_chain_id_numbers() {
    const header = fs.readFileSync(get_full_src_path('util/chains.h'), 'utf8')
    const source = fs.readFileSync(get_full_src_path('util/chains.c'), 'utf8')
    const ids = new Map()
    const pattern = /(?:#define|const\s+chain_id_t)\s+(C4_CHAIN_[A-Z0-9_]+)\s*=?\s*(?:CHAIN_ID\s*\([^,]+,\s*|CHAIN\s*\()\s*(0x[0-9a-fA-F]+|\d+)\s*\)/g
    for (const text of [header, source]) {
        pattern.lastIndex = 0
        let match
        while ((match = pattern.exec(text))) ids.set(match[1], Number(match[2]))
    }
    return ids
}

function load_default_chain_spec() {
    const spec = JSON.parse(fs.readFileSync(path.join(__dirname, '../chain_defaults/chains.json'), 'utf8'))
    const byId = new Map()
    for (const chain of spec.chains || []) byId.set(chain.id, chain)
    return byId
}

function prover_links(chain) {
    const urls = chain.prover || []
    if (urls.length == 0) throw new Error(`chains.json chain ${chain.name} (${chain.id}) has no prover`)
    return urls.map(url => {
        let host = url
        try { host = new URL(url).host } catch (_) { /* keep the raw value */ }
        return `<a href="${html_escape(url)}">${html_escape(host)}</a>`
    }).join('<br>')
}

function create_chain_table(section, chainIds, defaults, documentedIds) {
    section.children.forEach(child => create_chain_table(child, chainIds, defaults, documentedIds))
    if (!section.chains || section.chains.length == 0) return

    const rows = []
    section.chains.forEach((entry, index) => {
        if (!entry.chain_type) throw new Error(`CHAIN_DOC ${entry.id_symbol} is not followed by return C4_CHAIN_TYPE_*`)
        const id = chainIds.get(entry.id_symbol)
        if (id == null) throw new Error(`CHAIN_DOC uses unknown chain id ${entry.id_symbol}`)
        const spec = defaults.get(id)
        if (!spec) {
            console.warn(`skipping ${entry.name} (${id}): not registered in chains.json`)
            return
        }
        rows.push({ ...entry, id, index, spec })
        documentedIds.add(id)
    })

    rows.sort((a, b) => {
        const ao = CHAIN_TYPE_ORDER.indexOf(a.chain_type)
        const bo = CHAIN_TYPE_ORDER.indexOf(b.chain_type)
        const ai = ao < 0 ? CHAIN_TYPE_ORDER.length : ao
        const bi = bo < 0 ? CHAIN_TYPE_ORDER.length : bo
        return ai - bi || a.index - b.index
    })

    section.content.push('')
    section.content.push('<table>')
    section.content.push('  <thead>')
    section.content.push('    <tr>')
    section.content.push('      <th>Chain</th>')
    section.content.push('      <th>Chain Type</th>')
    section.content.push('      <th>Prover</th>')
    section.content.push('      <th>Comment</th>')
    section.content.push('    </tr>')
    section.content.push('  </thead>')
    section.content.push('  <tbody>')
    for (const row of rows) {
        const typeLabel = CHAIN_TYPE_LABEL[row.chain_type] || row.chain_type
        section.content.push('    <tr>')
        section.content.push(`      <td><strong>${html_escape(row.name)}</strong> (${row.id})</td>`)
        section.content.push(`      <td>${html_escape(typeLabel)}</td>`)
        section.content.push(`      <td>${prover_links(row.spec)}</td>`)
        section.content.push(`      <td>${html_escape(row.comment)}</td>`)
        section.content.push('    </tr>')
    }
    section.content.push('  </tbody>')
    section.content.push('</table>')
    section.content.push('')
}

function assert_defaults_are_documented(defaults, documentedIds) {
    for (const [id, chain] of defaults) {
        if (!documentedIds.has(id))
            throw new Error(`chains.json chain ${chain.name} (${id}) has no CHAIN_DOC in c4_chain_type`)
    }
}

// Names of external SSZ types (Consensus Specs). Members whose referenced type
// name appears here are linked to their external viewer entry instead of being
// dropped from the Referenced Types list. Populated by `parse_ssz_files` at
// the start of each run.
let _extern_type_names = new Set()

function parse_ssz_files(files, rpc_docs, extern_types) {
    _extern_type_names = new Set(Object.keys(extern_types || {}))
    let types = {}
    let sections = []
    for (let file of files) {
        const { types: t, sections: s } = parse_ssz_file(file)
        types = { ...types, ...t }
        add_sections(sections, s)
    }

    for (let section of sections) assign_path(section, '')
    for (let type of Object.values(types)) create_type(type, types)
    sections.forEach(s => create_rpc_table(s, sections, rpc_docs))
    const chainIds = load_chain_id_numbers()
    const defaults = load_default_chain_spec()
    const documentedIds = new Set()
    sections.forEach(s => create_chain_table(s, chainIds, defaults, documentedIds))
    assert_defaults_are_documented(defaults, documentedIds)

    return { types, sections }
}

function add_members(content, members, types, level = '    ', is_union = false) {
    members.forEach((member, i) => {
        if (member.type == 'Union') {
            let type = types[member.type_name]
            content.push(level + member.name + ' : Union [ ' + (member.comment ? ' # ' + member.comment : ''))
            add_members(content, type.members, types, level + '    ', true)
        }
        else if (is_union)
            content.push(level + member.type_name + (i < members.length - 1 ? ',' : ']') + ' # ' + (member.comment || member.name))
        else {
            if (member.type.endsWith('List') && member.type_name.indexOf('[') >= 0) {
                let subtype = member.type_name.split('[')[1].split(']')[0] + 'Union';
                if (types[subtype]) {
                    content.push(level + member.name + ' : List [ Union [ ' + (member.comment ? ' # ' + member.comment : ''))
                    add_members(content, types[subtype].members, types, level + '    ', true)
                    content[content.length - 1] = content[content.length - 1].replace(']', '] ]');
                    return;
                }
            }
            content.push(level + member.name + ' : ' + member.type_name + (member.comment ? ' # ' + member.comment : ''))
        }
    })
}

function add_references(content, members, types) {
    for (let member of members) {
        if (member.type == 'Union')
            add_references(content, types[member.type_name].members, types)
        else if (member.type == 'List' || member.type == 'Vector' || member.type == 'ProgressiveList' || member.type == 'ProgList')
            content.push(toCamelCase(member.args[0]))
        else if (member.type == 'Container')
            content.push(member.type_name)
    }
}

function create_type(type, types) {
    let content = []
    type.content = content
    if (type.is_union) return;
    content.push('\n## ' + type.type + '\n')
    content.push(type.comment)
    content.push('')
    content.push(`\nThe Type is defined in [src/${type.file}](${GITHUB_BLOB_BASE}/src/${type.file}#L${type.line_number}).\n`)
    content.push('')
    content.push('```python')
    content.push('class ' + type.type + '(Container):')
    add_members(content, type.members, types)
    content.push('```')
    content.push('')

    type.content = align(content, ' : ')
    type.content = align(type.content, ' # ')

    let refs = []
    add_references(refs, type.members, types)
    // Keep each name once, then drop anything we cannot link to: local types
    // (rendered as `[Name]()` and resolved by links.js against the page anchor)
    // or external types (rewritten to the Spec-Viewer URL from `extern_types`).
    refs = refs.filter((_, i, arr) => arr.indexOf(_) === i)
        .filter(_ => types[_] || _extern_type_names.has(_))
    if (refs.length > 0) {
        type.content.push('')
        type.content.push('**Referenced Types**')
        type.content.push('')
        for (let ref of refs)
            type.content.push(`- [${ref}]()`)
        type.content.push('')
    }


}

/**
 * Classify a member's referenced type.
 *
 * @param member Parsed SSZ member (see `parse_ssz_file`).
 * @param types Local SSZ types map.
 * @param extern_set Set of external type names (keys of `extern_types`).
 * @returns An object `{ ref, refKind }` where `ref` is the referenced type
 *   name (or `null` for primitives / byte leaves) and `refKind` is one of
 *   `'container'`, `'union'`, `'external'`, or `null`.
 */
function classify_member_ref(member, types, extern_set) {
    const args = member.args || []

    function classify(name) {
        if (!name) return { ref: null, refKind: null }
        if (types[name]) {
            return { ref: name, refKind: types[name].is_union ? 'union' : 'container' }
        }
        if (extern_set.has(name)) return { ref: name, refKind: 'external' }
        return { ref: null, refKind: null }
    }

    switch (member.type) {
        case 'Container':
            return classify(member.type_name)
        case 'Union': {
            let n = toCamelCase(args[0] || '')
            if (n && !n.endsWith('Union')) n += 'Union'
            return classify(n)
        }
        case 'List':
        case 'Vector':
        case 'ProgList':
        case 'ProgressiveList':
            // Named byte-list symbols (e.g. `ssz_bytes_1gib`) are leaves; the
            // display string carries the capacity already.
            if (BYTE_LIST_LIMIT[args[0]]) return { ref: null, refKind: null }
            return classify(toCamelCase(args[0] || ''))
        default:
            return { ref: null, refKind: null }
    }
}

/**
 * Build the SSZ type catalog consumed by the site renderer.
 *
 * The catalog carries one entry per local container / union and a
 * `external` map of consensus-spec types pointing to the Ethereum
 * Spec-Viewer. Markdown generation stays untouched; the catalog is a
 * parallel artifact that lets the renderer show an expandable type tree.
 *
 * @param types Local SSZ types collected by `parse_ssz_files`.
 * @param sections Section tree after `assign_path` and `create_summary_entries`.
 * @param extern_types Map `ColibriName → SpecName` of external SSZ types.
 * @param spec_viewer_base URL prefix for the Spec-Viewer hash.
 * @returns The catalog object ready to be `JSON.stringify`-ed.
 */
function build_ssz_catalog(types, sections, extern_types, spec_viewer_base) {
    const extern_set = new Set(Object.keys(extern_types || {}))

    // First dedicated section for each type: that is the published page where
    // `## TypeName` lives. Later duplicates (e.g. the same name reused in
    // another space) are ignored.
    const type_location = {}
    function visit(section) {
        if (section.types) {
            for (const t of section.types) {
                if (type_location[t.type]) continue
                const page = (section.full_path || '').replace(/^\/+/, '')
                if (page) type_location[t.type] = { page, anchor: t.type.toLowerCase() }
            }
        }
        if (section.children) section.children.forEach(visit)
    }
    sections.forEach(visit)

    const out = { types: {}, external: {} }

    const sorted_names = Object.keys(types).sort()
    for (const name of sorted_names) {
        const t = types[name]
        const entry = {
            kind: t.is_union ? 'union' : 'container',
            comment: (t.comment || '').trim(),
            file: t.file,
            line: t.line_number,
            sourceUrl: `${GITHUB_BLOB_BASE}/src/${t.file}#L${t.line_number}`,
        }
        const loc = type_location[name]
        if (loc) {
            entry.docPage = loc.page
            entry.anchor = loc.anchor
        }
        const members = (t.members || []).map(m => {
            const cls = classify_member_ref(m, types, extern_set)
            const member = {
                name: m.name,
                typeDisplay: m.type_name || m.type,
                comment: (m.comment || '').trim(),
                ref: cls.ref,
                refKind: cls.refKind,
            }
            // Expose the SSZ macro kind so the viewer can tell a plain
            // container reference from a list/vector/union wrapper.
            if (m.type) member.macro = m.type
            return member
        })
        if (t.is_union) entry.variants = members
        else entry.fields = members
        out.types[name] = entry
    }

    for (const name of Object.keys(extern_types).sort()) {
        const spec = extern_types[name]
        out.external[name] = {
            specName: spec,
            url: spec_viewer_base + spec,
        }
    }

    return out
}

module.exports = {
    parse_ssz_files,
    build_ssz_catalog,
}