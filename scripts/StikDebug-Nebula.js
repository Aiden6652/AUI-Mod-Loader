// ============================================================================
// StikDebug Script — Nebula iOS brk #0x70 签名页代写 handler  [R214 批量版]
// ============================================================================
// [R214] R213 真机证伪：iOS 18.6 上 154 次 vm_write 全 wr=1(InvalidAddress)，
// app 自写签名页 18.4+/26 全死，brk 调试器代写是唯一写入路径。
// R214 保留 brk 但改【攒批】：dylib 把要写的 hook 攒进队列（每 ~48 个一批），
// 一次 brk 陷入把整批交给本脚本，本脚本一次读入整批、逐条 M 写回、一次 pc+4。
// 握手次数从 154 压到个位数 —— M4 上脚本卡死拖死整机的暴露面同数量级下降。
//
// 寄存器约定（AAPCS64）：
//   批量 flush : x0=batch[] 基址, x1=count, x2=0x80000000|count（最高位=批量标志）
//   单次写(兼容): x0=dest, x1=src, x2=size（size<0x80000000）
// batch[] 每项 80 字节小端结构：{dest:u64 @+0}{size:u32 @+8}{data:64B @+12}{pad:4}
// ============================================================================
// 用途：配合 libnebula_standard.dylib，让 Il2CppInterop 的 inline hook
//       能写进 UnityFramework 的签名 __TEXT 页（iOS 18.4+/26 上 app 自己写不了）。
//
// 原理：dylib 的 DobbyCodePatch 发 brk #0x70 陷入本脚本。本脚本跑在 debugserver
//       侧（持 com.apple.private.cs.debugger），用 GDB RSP 的 M 命令把字节写回
//       目标地址 —— 发起者是调试器，TXM 放行，页权限全程不变（RX 保持 RX）。
//
// 寄存器约定（AAPCS64，nebula_break_write(dest=x0; src=x1; bytes=x2)）：
//   x0 = dest  目标地址（签名页里的 hook 点）
//   x1 = src   源地址（进程内 Dobby 生成的字节，本脚本用 m 命令读回）
//   x2 = bytes 字节数
//   pc+4 跳过 brk 本身继续执行。
//
// 【R192 修"AU + StikDebug 一起崩"】—— 纯脚本加固，零 dylib/DLL 改动：
//   双崩根因：dylib 发 brk #0x70 后必须脚本实时写回 + P20=pc+4 推进 PC。
//   脚本一旦停摆（卡死/异常退出/被后台冻结）→ brk 无人接 → 目标线程停在
//   未处理 SIGTRAP → AU 终止 + StikDebug 调试会话一起挂。
//   老版两个自杀点：① SIGSEGV 转发>2 次 break+detach ② 结尾 send_command('D')。
//   老版两个卡死点：③ 未处理 brk / 寄存器不全时 continue 但 PC 没推进 → 同一
//   brk 反复命中刷爆 debugserver ④ m<pc>,4 读指令失败时异常直接杀脚本。
//   R192：脚本永不主动退出（while(true)、无 D），所有 continue 前保证 PC 推进，
//   所有 send_command 容错。唯一目标是"brk 永远有人接"，不碰写回核心逻辑。
// ============================================================================

function littleEndianHexStringToNumber(hexStr) {
	const bytes = [];
	for (let i = 0; i < hexStr.length; i += 2) {
		bytes.push(parseInt(hexStr.substr(i, 2), 16));
	}
	let num = 0n;
	for (let i = 4; i >= 0; i--) {          // iOS 用户态地址最高字节为 0，读 5 字节足够
		num = (num << 8n) | BigInt(bytes[i]);
	}
	return num;
}

function numberToLittleEndianHexString(num) {
	const bytes = [];
	for (let i = 0; i < 5; i++) {
		bytes.push(Number(num & 0xFFn));
		num >>= 8n;
	}
	while (bytes.length < 8) bytes.push(0);
	return bytes.map(b => b.toString(16).padStart(2, '0')).join('');
}

function littleEndianHexToU32(hexStr) {
	return parseInt(hexStr.match(/../g).reverse().join(''), 16);
}

function extractBrkImmediate(u32) {
	return (u32 >> 5) & 0xFFFF;
}

// [R192] 统一的安全命令发送：任何异常都记日志并返回 null，绝不因单次命令杀脚本。
function cmd(s) {
	try {
		return send_command(s);
	} catch (e) {
		log(`[Nebula][R192] cmd 异常 ${s.substring(0, 24)}... : ${e}`);
		return null;
	}
}

// [R192] PC 推进：确保目标线程越过当前 brk，否则下一轮 c 会命中同一 brk 死循环。
function advancePC(pcNum, tid) {
	if (pcNum === null || !tid) return false;
	let r = cmd(`P20=${numberToLittleEndianHexString(pcNum + 4n)};thread:${tid};`);
	return r !== null;
}

// [R214] 从 hex 串的指定字节偏移读无符号整数（小端，GDB m 命令返回的是原始内存 hex）。
function readLE(hexStr, byteOff, nBytes) {
	let v = 0n;
	for (let i = 0; i < nBytes; i++) {
		const b = parseInt(hexStr.substr((byteOff + i) * 2, 2), 16);
		if (isNaN(b)) return null;
		v |= BigInt(b) << BigInt(8 * i);
	}
	return v;
}

// [R214] 从 GDB 的 m 命令分块读一段进程内存，拼成完整 hex 串。
function readMemHex(addr, len) {
	let out = "";
	for (let off = 0n; off < len; off += CHUNK_SIZE) {
		let n = off + CHUNK_SIZE <= len ? CHUNK_SIZE : len - off;
		let r = cmd(`m${(addr + off).toString(16)},${n.toString(16)}`);
		if (!r || !/^[0-9a-fA-F]+$/.test(r)) return null;
		out += r;
	}
	return out;
}

// [R214] 批量代写：x0=batch 基址, count=批量条目数。每项 80 字节：
//   {dest:u64 @+0}{size:u32 @+8}{data:64B @+12}{pad:4 @+76}
// 一次读入整批 -> 逐条 M 写回 -> 由调用方统一 advancePC 一次。
function writeBatch(batchAddr, count) {
	const ITEM = 80n;
	const DATA_OFF = 12n;
	const total = count * ITEM;
	const hex = readMemHex(batchAddr, total);
	if (hex === null) {
		log(`[Nebula][R214] !! 批量读失败 addr=0x${batchAddr.toString(16)} count=${count}`);
		return 0;
	}
	let ok = 0;
	for (let i = 0n; i < count; i++) {
		const base = i * ITEM;
		const dest = readLE(hex, Number(base), 8);
		const size = readLE(hex, Number(base + 8n), 4);
		if (dest === null || size === null || size === 0n || size > 64n) {
			log(`[Nebula][R214] !! 条目#${i} 解析异常 dest=${dest} size=${size}`);
			continue;
		}
		const dataHex = hex.substr(Number(base + DATA_OFF) * 2, Number(size) * 2);
		const wr = cmd(`M${dest.toString(16)},${size.toString(16)}:${dataHex}`);
		if (wr === "OK") {
			ok++;
		} else {
			log(`[Nebula][R214] !! 条目#${i} 写失败 dest=0x${dest.toString(16)} resp=${wr}`);
		}
	}
	return ok;
}

let pid = get_pid();
log(`[Nebula][R192] pid = ${pid}`);
let attachResponse = cmd(`vAttach;${pid.toString(16)}`);
log(`[Nebula] attach = ${attachResponse}`);

let validPatches = 0;
let invalidBreakpoints = 0;
const CHUNK_SIZE = 0x4000n;   // 16KB，和 dylib 侧 kBrkChunk 对齐；大块会卡死 app

// [R192] SIGSEGV(T0b) 转发计数：只记日志，不再因次数多而 break/detach。
const sigsegvForward = {};

// [R192] while(true)：脚本常驻，永不主动 detach。brk 必须永远有人接。
while (true) {
	let brkResponse;
	try {
		brkResponse = cmd(`c`);   // 继续执行，直到下一个 stop
	} catch (e) {
		log(`[Nebula][R192] continue 异常: ${e}`);
		continue;
	}
	if (brkResponse === null) {
		log(`[Nebula][R192] continue 返回 null，重试`);
		continue;
	}

	// ---- [R179] SIGSEGV(T0b) 转发给进程，绝不能用 c 吞掉 ----
	// R190 已从源头消除 null deref；万一仍出现，C0b 把信号投递给进程交 mono 转 NRE。
	// [R192] 去掉"转发>2 次就 break"——那会让脚本退出、后续 brk 无人接导致双崩。
	if (typeof brkResponse === 'string' && brkResponse.substring(0, 3) === 'T0b') {
		let segvPcM = /20:(?<reg>[0-9a-f]{16});/.exec(brkResponse);
		let segvPc = segvPcM ? segvPcM.groups['reg'] : '?';
		sigsegvForward[segvPc] = (sigsegvForward[segvPc] || 0) + 1;
		if (sigsegvForward[segvPc] <= 3) {
			log(`[Nebula] SIGSEGV@0x${segvPc} 第${sigsegvForward[segvPc]}次 → C0b 转发给进程(让mono转NRE)`);
		}
		cmd(`C0b`);   // 大写 C + 信号号 0b(SIGSEGV)：投递信号，不吞
		continue;
	}

	let tidMatch = /T[0-9a-f]+thread:(?<tid>[0-9a-f]+);/.exec(brkResponse);
	let tid = tidMatch ? tidMatch.groups['tid'] : null;
	let pcMatch = /20:(?<reg>[0-9a-f]{16});/.exec(brkResponse);
	let pc = pcMatch ? pcMatch.groups['reg'] : null;
	let x0Match = /00:(?<reg>[0-9a-f]{16});/.exec(brkResponse);
	let x0 = x0Match ? x0Match.groups['reg'] : null;
	let x1Match = /01:(?<reg>[0-9a-f]{16});/.exec(brkResponse);
	let x1 = x1Match ? x1Match.groups['reg'] : null;
	let x2Match = /02:(?<reg>[0-9a-f]{16});/.exec(brkResponse);
	let x2 = x2Match ? x2Match.groups['reg'] : null;

	if (!tid || !pc || !x0 || !x1 || !x2) {
		log(`[Nebula][R192] 寄存器不全 tid=${tid} pc=${pc} x0=${x0} x1=${x1} x2=${x2}`);
		// [R192] 有 pc 就推进，避免卡在同一 stop；无 pc 只能靠下一条 c（通常是新 stop）。
		if (pc) advancePC(littleEndianHexStringToNumber(pc), tid);
		invalidBreakpoints++;
		continue;
	}

	const pcNum   = littleEndianHexStringToNumber(pc);
	const destNum = littleEndianHexStringToNumber(x0);
	const srcNum  = littleEndianHexStringToNumber(x1);
	const sizeNum = littleEndianHexStringToNumber(x2);

	// 确认确实是 brk #0x70（不是别的 breakpoint 误入）
	let instrResp = cmd(`m${pcNum.toString(16)},4`);
	let brkImm = -1;
	if (instrResp && /^[0-9a-fA-F]+$/.test(instrResp)) {
		try { brkImm = extractBrkImmediate(littleEndianHexToU32(instrResp)); }
		catch (e) { log(`[Nebula][R192] 指令解析异常: ${instrResp}`); }
	}
	if (brkImm !== 0x70) {
		if (brkImm !== -1) log(`[Nebula][R192] 非 0x70 breakpoint (imm=0x${brkImm.toString(16)})，推进PC跳过`);
		// [R192] 关键：即使不是 0x70，只要停在 brk 上就必须推进 PC，否则死循环。
		advancePC(pcNum, tid);
		invalidBreakpoints++;
		continue;
	}
	invalidBreakpoints = 0;

	// [R214] 批量 flush 分支：x2 最高位=1（0x80000000|count）。
	//   x0 = batch[] 基址, x1 = count, x2 = 0x80000000|count。
	//   一次读入整批、逐条 M 写回、一次 pc+4 —— 握手从每 hook 一次压到每批一次。
	if ((sizeNum & 0x80000000n) !== 0n) {
		const count = srcNum;   // x1 = 条目数
		log(`[Nebula][R214] ===== 批量 flush: batch=0x${destNum.toString(16)} count=${count} =====`);
		const ok = writeBatch(destNum, count);
		validPatches += ok;
		log(`[Nebula][R214] 批量完成: ${ok}/${count} 写入成功，累计 ${validPatches} 条`);
		advancePC(pcNum, tid);   // 一次 pc+4 跳过 brk（不是每条一次）
		continue;
	}

	log(`[Nebula] patch #${validPatches + 1}: dest=0x${destNum.toString(16)} src=0x${srcNum.toString(16)} size=0x${sizeNum.toString(16)}`);

	if (sizeNum > 0x400000n) {
		log(`[Nebula] size 过大(>4MB)，跳过`);
	} else {
		for (let i = 0n; i < sizeNum; i += CHUNK_SIZE) {
			let chunkSize = i + CHUNK_SIZE <= sizeNum ? CHUNK_SIZE : sizeNum - i;
			let readRes = cmd(`m${(srcNum + i).toString(16)},${chunkSize.toString(16)}`);
			if (readRes && readRes.length > 0) {
				let wr = cmd(`M${(destNum + i).toString(16)},${chunkSize.toString(16)}:${readRes}`);
				if (wr !== "OK") {
					log(`[Nebula] !! 写失败 @offset 0x${i.toString(16)} resp=${wr}`);
					break;
				}
			} else {
				log(`[Nebula] !! 读源失败 @offset 0x${i.toString(16)}`);
				break;
			}
		}
		validPatches++;
		log(`[Nebula] ✓ 已写回一页 hook 字节，累计 ${validPatches} 次`);
	}

	// pc+4 跳过 brk #0x70（4 字节指令），让目标继续执行
	advancePC(pcNum, tid);
}

// [R192] 永不主动 detach —— 脚本常驻，brk 永远有人接。
log(`[Nebula][R192] 脚本异常终止（不应发生）：成功代写 ${validPatches} 次`);
