const fs = require('fs')
const path = require('path')
const { get_full_src_path } = require('./utils')

// Resolved path of the repository root. `cmake.js` is at
// `<repo>/scripts/doc/cmake.js`, so two levels up is the repo root.
const REPO_ROOT = path.resolve(__dirname, '..', '..')

function get_cmake_options() {

    // Tokenise a cmake argument list, honouring `"..."` quoting so that
    // descriptions like `"Build samples (optional)"` stay in one token.
    function cmake_tokens(line) {
        let split = line.trim().split(/( +|\")/g)
        let tokens = ['']
        let quote = false
        for (let i = 0; i < split.length; i++) {
            if (i % 2 == 0) {
                if (quote)
                    tokens[tokens.length - 1] += split[i]
                else
                    tokens.push(split[i])
            }
            else if (split[i] == '"') quote = !quote
            else if (quote)
                tokens[tokens.length - 1] += split[i]
        }
        return tokens.filter(_ => _)
    }

    // Resolve the section label for a CMakeLists.txt path. The root
    // `CMakeLists.txt` is labelled `root`; nested ones are labelled with the
    // name of their containing directory (e.g. `src`, `libs`, `eth`).
    function section_label(cmakeFile) {
        const resolved = path.resolve(cmakeFile)
        const parent = path.dirname(resolved)
        if (parent === REPO_ROOT) return 'root'
        return path.basename(parent)
    }

    // Extract the argument list from a `option(...)` or `set(...)` call,
    // tolerating descriptions that contain `)`. The regex picks the last `)`
    // on the line so inner parens do not cut the arguments short. `name` is
    // escaped so metacharacters in future callers are not treated as regex.
    function parse_call(line, name) {
        const escaped = name.replace(/[.*+?^${}()|[\]\\]/g, '\\$&')
        const m = line.match(new RegExp('^' + escaped + '\\s*\\(([\\s\\S]*)\\)\\s*$'))
        if (!m) return null
        return cmake_tokens(m[1])
    }

    function read_dir(dir) {
        if (dir.endsWith('CMakeLists.txt')) {
            let content = fs.readFileSync(dir, 'utf8').split('\n')
            const label = section_label(dir)
            for (let line of content) {
                const trimmed = line.trim()
                if (trimmed.startsWith('option(')) {
                    const tokens = parse_call(trimmed, 'option')
                    if (!tokens || tokens.length < 1) continue
                    const [name, description, val] = tokens
                    // An `option()` is the canonical definition. Never let a
                    // later `set(... CACHE ... FORCE)` with a binding-specific
                    // override replace it.
                    options[name] = {
                        path: label,
                        default: val || '',
                        description: description || '',
                        source: 'option'
                    }
                }
                // `set(NAME default CACHE STRING "description")` for string-valued options.
                // Skip `FORCE` overrides and any `set()` that targets a name already
                // defined by an `option()` -- those are wiring overrides for
                // specific build configurations and would otherwise clobber the
                // real option description in the generated docs.
                else if (trimmed.startsWith('set(') && line.includes('CACHE')) {
                    if (/\bFORCE\b/.test(trimmed)) continue
                    const tokens = parse_call(trimmed, 'set')
                    if (!tokens) continue
                    const cacheIdx = tokens.indexOf('CACHE')
                    if (cacheIdx < 1) continue
                    const name = tokens[0]
                    if (options[name] && options[name].source === 'option') continue
                    options[name] = {
                        path: label,
                        default: cacheIdx > 1 ? tokens[1] : '',
                        description: tokens[cacheIdx + 2] || '',
                        source: 'set'
                    }
                }
            }
        }
        else if (fs.statSync(dir).isDirectory())
            fs.readdirSync(dir).forEach(file => read_dir(dir + '/' + file))
    }

    let options = {
        CMAKE_BUILD_TYPE: {
            path: 'root',
            default: 'Release',
            description: 'Build type (Debug, Release, RelWithDebInfo, MinSizeRel)',
            source: 'builtin'
        },
        INCLUDE: {
            path: 'root',
            default: '',
            description: 'Path to additional CMakeLists.txt Dir, which will included into the build, allowing to extend the binaries.',
            source: 'builtin'
        }
    };

    ['../src', '../libs', '../CMakeLists.txt'].map(get_full_src_path).forEach(read_dir)

    const content = Object.values(options).map(o => o.path).filter((p, i, a) => a.indexOf(p) == i).map(sectionPath => {
        return '## ' + (sectionPath || 'Cmake') + ' options \n\n' +
            '| Flag | descr  | default |\n' +
            '| :--- | :----- | :----- |\n' +
            Object.keys(options).sort().filter(k => options[k].path == sectionPath).map(
                name => `| **${name}** | ${options[name].description} | ${options[name].default || ''}  |`
            )
                .join('\n') + '\n\n'

    }).join('\n\n').split('\n')

    return [{
        title: 'CMake',
        path: '/building/cmake-colibri-lib.md',
        level: 1,
        children: [],
        types: [],
        parent_title: null,
        content: content
    }]
}

module.exports = { get_cmake_options }
