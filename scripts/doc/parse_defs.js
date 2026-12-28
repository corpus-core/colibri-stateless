#!/usr/bin/env node

const fs = require('fs');
const path = require('path');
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

function add_function_def(sections, line, doc_comment, file, line_number) {
    let section = sections.at(-1)
    if (!section) return
    let ns = line.indexOf('NONNULL_FOR(')
    let ne = line.indexOf(');')

    if (ns > -1 && ne > ns)
        line = line.substring(0, ns) + line.substring(ne + 2)

    const last_line = line.trim().split('\n').at(-1)
    // prover_t* c4_create_prover_ctx(char* method, char* params, uint64_t chain_id, uint32_t flags);
    let p = last_line.indexOf('(')
    let fn = p >= 0 ? last_line.substring(0, p).trim().split(' ').at(-1) : last_line.trim().split(' ').at(-1).replace(';', '').trim()
    // typedef void (*c4_parallel_for_fn)(int begin, ...); is named after the pointer, not its return type
    const fn_ptr = last_line.match(/^\s*typedef\b.*?\(\s*\*\s*(\w+)\s*\)/)
    if (fn_ptr) fn = fn_ptr[1]

    section.content.push('\n## ' + fn)
    const display_file = file.startsWith('../') ? file.substring(3) : file
    section.content.push(`[${display_file}](${GITHUB_BLOB_BASE}/src/${file}#L${line_number})`)
    section.content.push('')
    section.content.push(doc_comment.comment)
    section.content.push('')

    section.content.push('```c')
    section.content.push(line)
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

function handle_doc_comment(line, doc_comment, sections, file, line_number) {
    if (line.trim().startsWith('*/')) {
        doc_comment.open = false
        return true
    }
    else if (line.trim().startsWith('*')) {
        line = line.trim().substring(2)
        if (line.startsWith('@param')) doc_comment.params[line.split(' ')[1]] = line.split(' ').slice(2).join(' ')
        else if (line.startsWith('@return')) doc_comment.returns = line.split(' ').slice(1).join(' ')
        else doc_comment.comment += '\n' + line
    }
    else if (doc_comment && doc_comment.open) {
        doc_comment.comment += '\n' + line
    }
    else if (line.trim().endsWith(';')) {
        doc_comment.statement += '\n' + line
        add_function_def(sections, doc_comment.statement.trim(), doc_comment, file, line_number)
        return false
    }
    else
        doc_comment.statement += '\n' + line
    return true;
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
        if (line.trim().startsWith('/**')) doc_comment = {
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
        let link = `${doc_url}/${doc_id(rpc.method)}`
        if (rpc.method.startsWith('colibri_')) link = `colibri-rpc-methods/${rpc.method.toLowerCase()}.md`
        const methodLink = `<a href="${link}" target="_blank" rel="noopener noreferrer">${rpc.method}</a>`;
        const statusIcon = rpc.status == 'proofable' ? '✅' : (rpc.status == 'local' ? '🟢' : '❌');

        section.content.push('    <tr>');
        section.content.push(`      <td>${methodLink}</td>`);
        // The comment of the RPC_METHOD entry restricts the status, see c4_eth_classify_method().
        const restriction = rpc.comment.includes('PAP mode only') ? '<br>PAP only' : '';
        section.content.push(`      <td style="text-align: center;">${statusIcon}${restriction}</td>`);
        section.content.push(`      <td>${html_link(rpc.data_type)}</td>`);
        section.content.push(`      <td>${html_link(rpc.proof_type)}</td>`);
        section.content.push('    </tr>');

        let s = find_section_for_type(sections, rpc.proof_type)
        if (s) {
            if (!s.content.length || !s.content.at(-1).startsWith('- '))
                s.content.push('\nThis Proof is used for the following RPC-Methods:\n')
            s.content.push(`- [${rpc.method}](${link}) ${rpc.comment}`.trim())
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

function parse_ssz_files(files, rpc_docs) {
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

    return sections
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
    refs = refs.filter((_, i, arr) => arr.indexOf(_) === i).filter(_ => types[_])
    if (refs.length > 0) {
        type.content.push('')
        type.content.push('**Referenced Types**')
        type.content.push('')
        for (let ref of refs)
            type.content.push(`- [${ref}]()`)
        type.content.push('')
    }


}

module.exports = {
    parse_ssz_files
}