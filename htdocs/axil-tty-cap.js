/*
 * axil-tty-bridge.js — Browser WebAssembly bridge for terminal rendering.
 * Provides the "tty" WASM capability module using xterm.js.
 */

function readWasmStr(memory, ptr, len) {
	if (!memory || !ptr || len <= 0) return '';
	return new TextDecoder().decode(new Uint8Array(memory.buffer, ptr, len));
}

function getExport(exports, names) {
	if (!exports) return null;
	for (const name of names) {
		if (typeof exports[name] === 'function') return exports[name];
	}
	return null;
}

export function createAxilTtyBridge(root, getWasm) {
	let term = null;
	let attachedEl = null;
	let fit = null;
	let busUnsub = null;
	let will_echo = true;
	let line_buf = "";
	const LINE_MAX = 1024;
	let resizeRaf = 0;
	let resizeObs = null;
	let scrollbackBuf = [];
	let scrollbackBytes = 0;
	const SCROLLBACK_MAX_CHUNKS = 256;
	const SCROLLBACK_MAX_BYTES = 32768;

	function recordScrollback(chunk) {
		if (!chunk || typeof chunk !== 'string') return;
		scrollbackBuf.push(chunk);
		scrollbackBytes += chunk.length;
		while (scrollbackBuf.length > SCROLLBACK_MAX_CHUNKS || scrollbackBytes > SCROLLBACK_MAX_BYTES) {
			const dropped = scrollbackBuf.shift();
			if (dropped) scrollbackBytes -= dropped.length;
		}
	}

	function replayScrollback() {
		if (!term || scrollbackBuf.length === 0) return;
		for (const chunk of scrollbackBuf) {
			try { term.write(chunk); } catch (_) {}
		}
	}

	function attachTerm(termEl, TerminalClass) {
		if (term) return;
		const lineMode = termEl.getAttribute('data-line-mode') !== 'false';
		will_echo = !lineMode;
		term = new TerminalClass({
			cursorBlink: true,
			theme: { background: '#0a0a0c', foreground: '#e0e0e0' }
		});

		function sendNaws() {
			if (!term || !window.__axil_ws || !window.__axil_ws.send) return;
			const cols = term.cols || 80;
			const rows = term.rows || 25;
			const naws = new Uint8Array([
				255, 250, 31,
				(cols >> 8) & 0xff, cols & 0xff,
				(rows >> 8) & 0xff, rows & 0xff,
				255, 240
			]);
			window.__axil_ws.send(naws);
		}

		function sendOut(text) {
			const wasm = getWasm ? getWasm() : null;
			const fn = getExport(wasm, ['wasm_term_on_input']);
			const malloc = getExport(wasm, ['malloc']);
			const free = getExport(wasm, ['free']);
			if (fn && malloc && free && wasm && wasm.memory) {
				const bytes = new TextEncoder().encode(text);
				const ptr = malloc(bytes.length);
				const uptr = ptr >>> 0;
				if (uptr + bytes.length <= wasm.memory.buffer.byteLength) {
					new Uint8Array(wasm.memory.buffer, uptr, bytes.length).set(bytes);
					fn(ptr, bytes.length);
				}
				free(ptr);
			} else if (typeof window !== 'undefined' && typeof window.__stele_post_to_worker === 'function') {
				window.__stele_post_to_worker({ type: 'stele:tty_input', data: text });
			} else if (typeof window !== 'undefined' && typeof window.__stele_tty_input === 'function') {
				window.__stele_tty_input(text);
			} else if (window.__axil_ws && window.__axil_ws.send) {
				window.__axil_ws.send(text);
			}
		}

		const FitClass = (window.FitAddon && (window.FitAddon.FitAddon || window.FitAddon)) || null;
		if (FitClass) {
			try {
				fit = new FitClass();
				term.loadAddon(fit);
			} catch (e) {
				console.warn('[axil-tty] Failed to load FitAddon:', e);
				fit = null;
			}
		}

		delete termEl.__attaching;
		delete termEl.__attached;
		term.open(termEl);
		attachedEl = termEl;
		replayScrollback();
		if (fit && typeof requestAnimationFrame === 'function') {
			requestAnimationFrame(() => {
				try { fit.fit(); } catch (_) {}
			});
		}

		function scheduleFit() {
			if (resizeRaf && typeof cancelAnimationFrame === 'function') cancelAnimationFrame(resizeRaf);
			if (typeof requestAnimationFrame === 'function') {
				resizeRaf = requestAnimationFrame(() => {
					resizeRaf = 0;
					if (fit) {
						try { fit.fit(); } catch (_) {}
					}
				});
			}
		}

		if (typeof window !== 'undefined' && window.addEventListener) {
			window.addEventListener('resize', scheduleFit);
		}

		if (typeof ResizeObserver !== 'undefined') {
			try {
				resizeObs = new ResizeObserver(() => scheduleFit());
				resizeObs.observe(termEl);
				if (termEl.parentElement) resizeObs.observe(termEl.parentElement);
			} catch (_) {
				resizeObs = null;
			}
		}

		term.onResize(() => sendNaws());

		termEl.addEventListener('focusin', () => {
			const holder = document.getElementById('holder');
			if (holder) holder.classList.add('terminal-mode');
		});
		termEl.addEventListener('focusout', () => {
			const holder = document.getElementById('holder');
			if (holder) holder.classList.remove('terminal-mode');
		});

		term.onData((data) => {
			if (lineMode && !will_echo) {
				if (!data.includes('\x1b')) {
					for (const ch of data.replace(/\r\n/g, '\n')) {
						if (ch === '\r' || ch === '\n') {
							sendOut(line_buf + '\n');
							term.write('\r\n');
							line_buf = '';
						} else if (ch === '\x7f' || ch === '\b') {
							if (line_buf.length) {
								line_buf = line_buf.slice(0, -1);
								term.write('\b \b');
							}
						} else if (ch === ' ' || (ch > ' ' && ch < '\x7f') || ch > '\x9f') {
							if (line_buf.length < LINE_MAX) {
								line_buf += ch;
								term.write(ch);
							}
						}
					}
				}
				return;
			}
			sendOut(data);
		});

		// Subscribe to underlying text streams from the shared axil bus
		if (busUnsub) {
			busUnsub();
			busUnsub = null;
		}
		if (window.__axil_ws && window.__axil_ws.subscribe) {
			busUnsub = window.__axil_ws.subscribe((bytes, isText) => {
				if (!isText && bytes.length >= 2 && bytes[0] === 0x23 && bytes[1] === 0x62) {
					// Magic '#b' BCP protocol frame — handled by WASM BCP decoder, suppress from terminal
					return;
				}
				if (!isText && bytes.length > 0 && bytes[0] === 255) {
					// Telnet IAC negotiation — parse and suppress from terminal
					if (bytes.length >= 3) {
						if (bytes[1] === 252) { // WONT
							if (bytes[2] === 1) { // TELOPT_ECHO
								will_echo = false;
							}
						} else if (bytes[1] === 251) { // WILL
							if (bytes[2] === 1) { // TELOPT_ECHO
								will_echo = true;
							}
						} else if (bytes[1] === 253 && bytes[2] === 31) { // DO TELOPT_NAWS
							sendNaws();
						}
					}
					return;
				}

				// Clean ANSI or text stream
				const decoded = new TextDecoder().decode(bytes);
				recordScrollback(decoded);
				term.write(decoded);
			});
		}
	}

	function destroyInternal(preserveHistory = false) {
		if (resizeObs) {
			try { resizeObs.disconnect(); } catch (_) {}
			resizeObs = null;
		}
		if (resizeRaf) {
			cancelAnimationFrame(resizeRaf);
			resizeRaf = 0;
		}
		if (busUnsub) {
			busUnsub();
			busUnsub = null;
		}
		if (term) {
			try { term.dispose(); } catch (_) {}
			term = null;
		}
		if (attachedEl) {
			delete attachedEl.__attaching;
			delete attachedEl.__attached;
			attachedEl = null;
		}
		fit = null;
		line_buf = "";
		if (!preserveHistory) {
			scrollbackBuf = [];
			scrollbackBytes = 0;
		}
		will_echo = true;
	}

	return {
		mount() {
			const termEl = (root && root.matches && root.matches('[data-bud-terminal]'))
				? root
				: ((root && root.querySelector && root.querySelector('[data-bud-terminal]')) ||
				   (typeof document !== 'undefined' && document.querySelector && document.querySelector('[data-bud-terminal]')));
			if (!termEl) {
				if (term && term.element && (!document.contains || !document.contains(term.element))) {
					destroyInternal(true);
				}
				return;
			}

			if (term) {
				const isSameHost = (attachedEl === termEl) ||
					(term.element === termEl) ||
					(term.element && (termEl === term.element || (termEl.contains && termEl.contains(term.element))));
				if (isSameHost && (!document.contains || document.contains(termEl))) {
					return;
				}
				destroyInternal(true);
			}

			if (termEl.__attaching && (!document.contains || document.contains(termEl))) {
				return;
			}
			termEl.__attaching = true;
			attachedEl = termEl;

			function loadScript(src, fallbackSrc, cb) {
				const s = document.createElement('script');
				s.src = src;
				s.onload = () => cb(null);
				s.onerror = () => {
					if (fallbackSrc) {
						const fb = document.createElement('script');
						fb.src = fallbackSrc;
						fb.onload = () => cb(null);
						fb.onerror = (err) => cb(err);
						document.head.appendChild(fb);
					} else {
						cb(new Error(`Failed to load ${src}`));
					}
				};
				document.head.appendChild(s);
			}

			if (!document.querySelector('link[href*="xterm"]')) {
				const link = document.createElement('link');
				link.rel = 'stylesheet';
				link.href = '/vendor/xterm.css';
				link.onerror = () => {
					link.href = 'https://unpkg.com/@xterm/xterm@6.0.0/css/xterm.css';
				};
				document.head.appendChild(link);
			}

			let xtermDone = !!window.Terminal;
			let fitDone = !!(window.FitAddon && (window.FitAddon.FitAddon || window.FitAddon));

			function onScriptsReady() {
				delete termEl.__attaching;
				delete termEl.__attached;
				if (attachedEl !== termEl || (document.contains && !document.contains(termEl))) {
					return;
				}
				if (xtermDone && fitDone && window.Terminal) {
					attachTerm(termEl, window.Terminal);
				}
			}

			if (!xtermDone) {
				loadScript(
					'/vendor/xterm.js',
					'https://unpkg.com/@xterm/xterm@6.0.0/lib/xterm.js',
					() => { xtermDone = true; onScriptsReady(); }
				);
			}
			if (!fitDone) {
				loadScript(
					'/vendor/addon-fit.js',
					'https://unpkg.com/@xterm/addon-fit@0.11.0/lib/addon-fit.js',
					() => { fitDone = true; onScriptsReady(); }
				);
			}
			if (xtermDone && fitDone) {
				onScriptsReady();
			}
		},
		makeImports() {
			const globalScope = typeof window !== 'undefined' ? window : globalThis;
			return {
				term_write(str_ptr, str_len) {
					const exports = getWasm ? getWasm() : null;
					if (!exports || !exports.memory) return;
					const text = readWasmStr(exports.memory, str_ptr, str_len);
					if (typeof document === 'undefined' && typeof globalScope.__stele_worker_post === 'function') {
						globalScope.__stele_worker_post({ type: 'stele:tty_write', text });
						return;
					}
					recordScrollback(text);
					if (term) {
						term.write(text);
					}
				}
			};
		},
		writeText(text) {
			recordScrollback(text);
			if (term) {
				term.write(text);
			}
		},
		makeTtyImports() {
			return this.makeImports();
		},
		destroy() {
			destroyInternal(false);
		}
	};
}

const _ttyGlobal = typeof window !== 'undefined' ? window : globalThis;
_ttyGlobal.__wasm_capability_registry = _ttyGlobal.__wasm_capability_registry || {};
const _ttyFactory = (root, getWasm) => {
	const inst = createAxilTtyBridge(root, getWasm);
	if (typeof window !== 'undefined') {
		window.__axil_tty_bridge = inst;
	}
	return inst;
};
_ttyGlobal.__wasm_capability_registry.tty = _ttyFactory;
_ttyGlobal.__wasm_capability_registry['axil-tty'] = _ttyFactory;
if (typeof _ttyGlobal.registerWasmCapability === 'function') {
	_ttyGlobal.registerWasmCapability('tty', _ttyFactory);
	_ttyGlobal.registerWasmCapability('axil-tty', _ttyFactory);
}
if (typeof window !== 'undefined') {
	const _regMain = typeof window.registerSteleMainHandler === 'function'
		? window.registerSteleMainHandler
		: (type, fn) => {
			window.__stele_main_handlers = window.__stele_main_handlers || {};
			window.__stele_main_handlers[type] = fn;
		};
	_regMain('stele:tty_write', (msg) => { window.__axil_tty_bridge?.writeText?.(msg.text); });
} else {
	const _regWorker = typeof _ttyGlobal.registerSteleWorkerHandler === 'function'
		? _ttyGlobal.registerSteleWorkerHandler
		: (type, fn) => {
			_ttyGlobal.__stele_worker_handlers = _ttyGlobal.__stele_worker_handlers || {};
			_ttyGlobal.__stele_worker_handlers[type] = fn;
		};
	const _ttyEnc = new TextEncoder();
	_regWorker('stele:tty_input', (msg, workerClient) => {
		if (!workerClient?.slotInstances) return;
		for (const comp of workerClient.slotInstances.values()) {
			const fn = comp?.instance?.exports?.wasm_term_on_input || comp?.instance?.exports?.wasm_tty_on_input;
			const malloc = comp?.instance?.exports?.malloc;
			const free = comp?.instance?.exports?.free;
			if (fn && malloc && comp.memory) {
				const bytes = _ttyEnc.encode(msg.data || '');
				const ptr = malloc(bytes.length);
				if (ptr) {
					new Uint8Array(comp.memory.buffer, ptr, bytes.length).set(bytes);
					workerClient.beginTurn();
					try {
						fn(ptr, bytes.length);
					} finally {
						workerClient.flushTurn();
					}
					if (free) free(ptr);
				}
			}
		}
	});
}
