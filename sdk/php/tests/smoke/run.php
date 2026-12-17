<?php
/**
 * PHP-SDK 冒烟测试：连接 mock-server.php，在 error_reporting = E_ALL 下走一遍主要 API。
 * 不依赖真实的 xunsearch 服务端，用于在 CI 里覆盖多个 PHP 版本。
 * 用法:
 *   php tests/smoke/mock-server.php 28383 28384 &
 *   php tests/smoke/run.php            # 端口可用环境变量 XS_SMOKE_PORT 指定 index 端口，search 端口为其 +1
 */
error_reporting(-1);
$portIndex = getenv('XS_SMOKE_PORT') ? intval(getenv('XS_SMOKE_PORT')) : 28383;
$portSearch = $portIndex + 1;

// 等待 mock-server.php 就绪（需先在后台启动，见文件头）
for ($i = 0; $i < 50; $i++) {
	if (($fp = @fsockopen('127.0.0.1', $portSearch, $errno, $errstr, 0.1)) !== false) {
		fclose($fp);
		break;
	}
	usleep(100000);
}

// SDK 的错误处理器只接管 lib 目录内的错误；测试脚本自身的告警/弃用也记为失败
$warnings = array();
require dirname(__FILE__) . '/../../lib/XS.class.php';
XSErrorException::$prevHandler = function ($errno, $error, $file, $line) use (&$warnings) {
	$warnings[] = "[$errno] $error @ " . basename($file) . ":$line";
	return true;
};

$failed = 0;
function check($name, $fn, $expect = null)
{
	global $failed;
	try {
		$got = $fn();
		if (func_num_args() > 2 && $got !== $expect) {
			$failed++;
			echo "[FAIL] $name: expect " . json_encode($expect, JSON_UNESCAPED_UNICODE) . ', got ' . json_encode($got, JSON_UNESCAPED_UNICODE) . "\n";
			return;
		}
		echo "[OK]   $name\n";
	} catch (Throwable $e) {
		$failed++;
		echo "[FAIL] $name: " . get_class($e) . '(' . $e->getCode() . '): ' . $e->getMessage() . ' @ ' . basename($e->getFile()) . ':' . $e->getLine() . "\n";
	}
}

$ini = "project.name = smoke\nserver.index = 127.0.0.1:$portIndex\nserver.search = 127.0.0.1:$portSearch\n"
	. "[pid]\ntype = id\n[subject]\ntype = title\n[message]\ntype = body\n[chrono]\ntype = numeric\n"
	. "[cate]\ntype = string\nindex = self\ntokenizer = full\n[lon]\ntype = numeric\n[lat]\ntype = numeric\n";
$xs = new XS($ini);
$search = $xs->search;
$index = $xs->index;

check('search 结果解析', function () use ($search) {
	$ret = array();
	foreach ($search->setLimit(5)->search('测试 hello') as $doc) {
		$ret[] = array($doc->pid, $doc->subject, $doc->message, $doc->rank(), $doc->percent(), $doc->matched());
	}
	return $ret;
}, array(array('1', '测试标题一', '内容 测试 hello', 1, 90, array('测试', 'hello')), array('2', 'title two', 'body two', 2, 89, array('测试', 'hello'))));
check('count', function () use ($search) { return $search->count('测试'); }, 2);
check('dbTotal', function () use ($search) { return $search->dbTotal; }, 100);
check('facets', function () use ($search) {
	$search->setFacets(array('cate'))->search('hello');
	return $search->getFacets('cate');
}, array('2024' => 7, '2025' => 2));
check('getQuery', function () use ($search) { return $search->getQuery('subject:测试 hello'); }, 'Query((测试@1 AND hello@2))');
check('terms', function () use ($search) { return $search->terms('测试 hello'); }, array('测试', 'hello', 'B2024'));
check('highlight', function () use ($search) {
	$search->search('测试 hello');
	return $search->highlight('这是测试内容 hello world');
}, '这是<em>测试</em>内容 <em>hello</em> world');
check('highlight(null)', function () use ($search) { return $search->highlight(null); });
check('排序', function () use ($search) {
	$search->setSort('chrono')->setMultiSort(array('chrono' => true, 'pid' => false))->setGeodistSort(array('lon' => 120.1, 'lat' => 30.2));
	return true;
}, true);
check('addRange 单边为 null', function () use ($search) {
	$search->addRange('chrono', 1, null)->addRange('chrono', null, 9)->addRange('chrono', '', false);
	return true;
}, true);
check('其它查询设置', function () use ($search) {
	$search->addWeight('subject', '测试')->setCollapse('chrono', 2)->setCutOff(50, 1.2)->setFuzzy()->setAutoSynonyms()->setRequireMatchedTerm();
	return true;
}, true);
check('getCorrectedQuery', function () use ($search) { return $search->getCorrectedQuery('ceshi'); }, array('测试', ''));
check('getExpandedQuery', function () use ($search) { return $search->getExpandedQuery('测'); }, array('测试一下'));
check('getRelatedQuery', function () use ($search) { return $search->getRelatedQuery('测试', 3); }, array('内容 测试 hello', 'body two'));
check('getHotQuery', function () use ($search) { return is_array($search->getHotQuery(5)); }, true);
check('getAllSynonyms', function () use ($search) { return $search->getAllSynonyms(); }, array('a' => array('b', 'c'), 'd' => array('e')));
check('getSynonyms', function () use ($search) { return $search->getSynonyms('t'); }, array('syn1', 'syn2'));
check('setDb/addDb', function () use ($search) { $search->setDb('db2')->addDb('db3'); $search->setDb(null); return true; }, true);
check('SCWS 分词', function () {
	$t = new XSTokenizerScws();
	$words = array();
	foreach ($t->getResult('测试一下') as $w) {
		$words[] = $w['word'];
	}
	return array($words, $t->hasWord('测试', 'n'), $t->getVersion());
}, array(array('测试', '一下'), true, '1.2.3'));
check('内置分词器', function () {
	$s = new XSTokenizerSplit('/');
	$x = new XSTokenizerXlen('2');
	$t = new XSTokenizerXstep('2');
	return array($s->getTokens('a/b'), $x->getTokens('abcd'), $t->getTokens('abcd'));
}, array(array('a', 'b'), array('ab', 'cd'), array('ab', 'abcd')));
check('索引 add/update/del', function () use ($index) {
	$doc = new XSDocument(array('pid' => 1, 'subject' => '测试', 'message' => 'body', 'chrono' => 20240101));
	$index->add($doc);
	$doc->addTerm('message', 'extra', 2);
	$doc->addIndex('subject', 'more text');
	$index->update($doc);
	$index->update(new XSDocument(array('pid' => 2, 'subject' => null, 'message' => null, 'chrono' => null)));
	$index->del(array(1, 2));
	$index->del('x', 'subject');
	return true;
}, true);
check('索引缓冲区', function () use ($index) {
	$index->openBuffer(1);
	for ($i = 0; $i < 50; $i++) {
		$index->add(new XSDocument(array('pid' => $i, 'subject' => str_repeat('标题', 10), 'message' => 'm')));
	}
	$index->addSynonym('a', 'b');
	$index->closeBuffer();
	$index->delSynonym('a');
	return true;
}, true);
check('索引维护命令', function () use ($index) {
	$index->flushIndex();
	$index->flushLogging();
	$index->beginRebuild();
	$index->endRebuild();
	$index->clean();
	$index->setDb('db2');
	return $index->getCustomDict();
}, "foo\nbar");
check('XS::convert', function () { return array_map('bin2hex', XS::convert(array('中', 'a'), 'GBK', 'UTF-8')); }, array('d6d0', '61'));
check('scheme 序列化', function () use ($xs) { return count(unserialize(serialize($xs->scheme))->getAllFields()); }, 7);
check('XSCommand 封包与 arg 属性', function () {
	$cmd = new XSCommand(['cmd' => XS_CMD_TIMEOUT, 'arg' => 0x012c, 'blen' => 9]);
	$big = new XSCommand(1, '7', true, 123, str_repeat('b', 300));
	return array(bin2hex((string) $cmd), $cmd->arg1, $cmd->arg2, $cmd->getArg(), strlen((string) $big));
}, array('03012c0000000000', 1, 0x2c, 300, 8 + 3 + 255));
check('连接地址解析', function () {
	$ret = array();
	foreach (array(8383, 'a.b:99', '/s.sock', 'file:///tmp/x') as $conn) {
		$ep = XSEndpoint::parse($conn);
		$ret[] = $ep->type->name . '|' . $ep;
	}
	return $ret;
}, array('Tcp|localhost:8383', 'Tcp|a.b:99', 'Unix|unix:///s.sock', 'File|file:///tmp/x'));
check('连接状态', function () use ($search) {
	$before = array($search->connected, $search->project, $search->hasRespond());
	$search->close();
	$closed = $search->connected;
	return array($before, $closed, $search->reopen()->connected);
}, array(array(true, 'smoke', false), false, true));
check('连接失败抛 XSException 且保留错误码信息', function () {
	$x = new XS("project.name=t\nserver.search=127.0.0.1:1\n[id]\ntype=id\n");
	try {
		$x->search;
	} catch (XSException $e) {
		return get_class($e) === 'XSException' && strpos($e->getMessage(), '(C#') !== false;
	}
	return false;
}, true);

foreach (array_unique($warnings) as $w) {
	$failed++;
	echo "[WARN] $w\n";
}
echo $failed === 0 ? "\nALL PASSED (PHP " . PHP_VERSION . ")\n" : "\n$failed FAILED (PHP " . PHP_VERSION . ")\n";
exit($failed === 0 ? 0 : 1);
