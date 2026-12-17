<?php
/**
 * xunsearch 协议的最小模拟服务端，仅供 SDK 冒烟测试使用（不做真实检索）
 * 用法: php mock-server.php <port_index> <port_search>
 */
require dirname(__FILE__) . '/../../lib/xs_cmd.inc.php';
$srv = [];
foreach ([$argv[1], $argv[2]] as $p) $srv[] = stream_socket_server("tcp://127.0.0.1:$p", $e, $es) or die("listen $p: $es\n");
$clients = []; $bufs = [];
function out($c, $cmd, $arg = 0, $buf = '', $buf1 = '') {
	fwrite($c, pack('CCCCI', $cmd, ($arg >> 8) & 0xff, $arg & 0xff, strlen($buf1), strlen($buf)) . $buf . $buf1);
}
function ok($c, $arg, $buf = '') { out($c, XS_CMD_OK, $arg, $buf); }
function handle($c, $h, $buf, $buf1) {
	$cmd = $h['cmd']; $arg1 = $h['arg1'];
	if ($cmd & 0x80) return;                      // no-answer commands
	switch ($cmd) {
	case XS_CMD_USE: ok($c, XS_CMD_OK_PROJECT); break;
	case XS_CMD_TIMEOUT: ok($c, XS_CMD_OK_TIMEOUT_SET); break;
	case XS_CMD_QUIT: return false;
	case XS_CMD_INDEX_SET_DB: ok($c, XS_CMD_OK_DB_CHANGED); break;
	case XS_CMD_INDEX_SUBMIT: case XS_CMD_INDEX_REMOVE: case XS_CMD_INDEX_EXDATA: case XS_CMD_INDEX_SYNONYMS:
		ok($c, XS_CMD_OK_RQST_FINISHED); break;
	case XS_CMD_INDEX_CLEAN_DB: ok($c, XS_CMD_OK_DB_CLEAN); break;
	case XS_CMD_INDEX_COMMIT: ok($c, XS_CMD_OK_DB_COMMITED); break;
	case XS_CMD_INDEX_REBUILD: ok($c, XS_CMD_OK_DB_REBUILD); break;
	case XS_CMD_FLUSH_LOGGING: ok($c, XS_CMD_OK_LOG_FLUSHED); break;
	case XS_CMD_INDEX_USER_DICT: ok($c, XS_CMD_OK_INFO, "foo\nbar"); break;
	case XS_CMD_SEARCH_DB_TOTAL: ok($c, XS_CMD_OK_DB_TOTAL, pack('I', 100)); break;
	case XS_CMD_SEARCH_GET_TOTAL: ok($c, XS_CMD_OK_SEARCH_TOTAL, pack('I', 2)); break;
	case XS_CMD_SEARCH_GET_RESULT:
		ok($c, XS_CMD_OK_RESULT_BEGIN, pack('I', 2));
		out($c, XS_CMD_SEARCH_RESULT_FACETS, 0, pack('CCI', 4, 4, 7) . '2024' . pack('CCI', 4, 4, 2) . '2025');
		foreach ([[1, '测试标题一', '内容 测试 hello'], [2, 'title two', 'body two']] as $i => $d) {
			out($c, XS_CMD_SEARCH_RESULT_DOC, 0, pack('IIIif', $d[0], $i + 1, 1, 90 - $i, 1.5));
			out($c, XS_CMD_SEARCH_RESULT_FIELD, 0, (string)$d[0]);
			out($c, XS_CMD_SEARCH_RESULT_FIELD, 1, $d[1]);
			out($c, XS_CMD_SEARCH_RESULT_FIELD, 255, $d[2]);   // body 字段固定 vno 255
			out($c, XS_CMD_SEARCH_RESULT_FIELD, 3, '2024');
			out($c, XS_CMD_SEARCH_RESULT_MATCHED, 0, '测试 hello');
		}
		ok($c, XS_CMD_OK_RESULT_END); break;
	case XS_CMD_SEARCH_ADD_LOG: ok($c, XS_CMD_OK_LOGGED); break;
	case XS_CMD_SEARCH_GET_SYNONYMS: ok($c, XS_CMD_OK_RESULT_SYNONYMS, $arg1 == 2 ? "syn1\nsyn2" : "a\tb\tc\nd\te"); break;
	case XS_CMD_SEARCH_SCWS_GET:
		if ($arg1 == XS_CMD_SCWS_GET_RESULT || $arg1 == XS_CMD_SCWS_GET_TOPS) {
			$code = $arg1 == XS_CMD_SCWS_GET_RESULT ? XS_CMD_OK_SCWS_RESULT : XS_CMD_OK_SCWS_TOPS;
			ok($c, $code, pack('I', 0) . 'n' . "\0\0\0" . '测试');
			ok($c, $code, pack('I', 6) . 'v' . "\0\0\0" . '一下');
			ok($c, $code, '');
		} else ok($c, XS_CMD_OK_INFO, $arg1 == XS_CMD_SCWS_HAS_WORD ? 'OK' : '1.2.3');
		break;
	case XS_CMD_QUERY_GET_STRING: ok($c, XS_CMD_OK_QUERY_STRING, 'Query((测试@1 AND hello@2))'); break;
	case XS_CMD_QUERY_GET_TERMS: ok($c, XS_CMD_OK_QUERY_TERMS, '测试 hello B2024 C:subject'); break;
	case XS_CMD_QUERY_GET_CORRECTED: ok($c, XS_CMD_OK_QUERY_CORRECTED, "测试\n"); break;
	case XS_CMD_QUERY_GET_EXPANDED:
		ok($c, XS_CMD_OK_RESULT_BEGIN);
		out($c, XS_CMD_SEARCH_RESULT_FIELD, 0, '测试一下');
		ok($c, XS_CMD_OK_RESULT_END); break;
	default: ok($c, 0);
	}
	return true;
}
while (true) {
	$r = array_merge($srv, $clients); $w = $x = null;
	if (stream_select($r, $w, $x, null) < 1) continue;
	foreach ($r as $s) {
		if (in_array($s, $srv, true)) { $c = stream_socket_accept($s); $clients[(int)$c] = $c; $bufs[(int)$c] = ''; continue; }
		$id = (int)$s; $d = fread($s, 65536);
		if ($d === '' || $d === false) { fclose($s); unset($clients[$id], $bufs[$id]); continue; }
		$bufs[$id] .= $d;
		while (strlen($bufs[$id]) >= 8) {
			$h = unpack('Ccmd/Carg1/Carg2/Cblen1/Iblen', $bufs[$id]);
			$need = 8 + $h['blen'] + $h['blen1'];
			if (strlen($bufs[$id]) < $need) break;
			$buf = substr($bufs[$id], 8, $h['blen']); $buf1 = substr($bufs[$id], 8 + $h['blen'], $h['blen1']);
			$bufs[$id] = substr($bufs[$id], $need);
			if (handle($s, $h, $buf, $buf1) === false) { fclose($s); unset($clients[$id], $bufs[$id]); break; }
		}
	}
}
