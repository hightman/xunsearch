<?php
/**
 * XSIndex 类定义文件
 *
 * @author hightman
 * @link http://www.xunsearch.com/
 * @copyright Copyright &copy; 2011 HangZhou YunSheng Network Technology Co., Ltd.
 * @license http://www.xunsearch.com/license/
 * @version $Id$
 */

/**
 * XS 索引管理
 * 添加/删除/修改索引数据
 * 
 * @author hightman <hightman@twomice.net>
 * @version 1.0.0
 * @package XS
 */
class XSIndex extends XSServer
{
	private $_buf = '';
	private $_bufSize = 0;
	private $_incr = array();
	private $_valuesOk = null;
	private $_rebuild = false;
	private static $_adds = array();

	/**
	 * 增加一个同步索引服务器
	 * @param string $conn 索引服务端连接参数
	 * @return XSServer
	 * @throw XSException 出错时抛出异常
	 */
	public function addServer($conn)
	{
		$srv = new XSServer($conn, $this->xs);
		self::$_adds[] = $srv;
		$this->_valuesOk = null;	// 新加的服务器也要核对版本
		return $srv;
	}

	/**
	 * 执行服务端指令并获取返回值
	 * 重写此方法是为了同步到额外增加的多个索引服务端
	 */
	#[\Override]
	public function execCommand(XSCommand|array|int $cmd, int $res_arg = XS_CMD_NONE, int $res_cmd = XS_CMD_OK): XSCommand|bool
	{
		$res = parent::execCommand($cmd, $res_arg, $res_cmd);
		foreach (self::$_adds as $srv) {
			$srv->execCommand($cmd, $res_arg, $res_cmd);
		}
		return $res;
	}

	/**
	 * 完全清空索引数据
	 * 如果当前数据库处于重建过程中将禁止清空
	 * @return XSIndex 返回自身对象以支持串接操作
	 * @see beginRebuild
	 */
	public function clean()
	{
		$this->execCommand(XS_CMD_INDEX_CLEAN_DB, XS_CMD_OK_DB_CLEAN);
		return $this;
	}

	/**
	 * 添加文档到索引中
	 * 特别要注意的是: 系统不会自动检测主键是否冲突, 即便已存在相同主键也会添加进去
	 * @param XSDocument $doc
	 * @return XSIndex 返回自身对象以支持串接操作
	 * @see update
	 */
	public function add(XSDocument $doc)
	{
		return $this->update($doc, true);
	}

	/**
	 * 更新索引文档
	 * 该方法相当于先根据主键删除已存在的旧文档, 然后添加该文档
	 * 如果你能明确认定是新文档, 则建议使用 {@link add}
	 *
	 * 统计类型字段 (type = counter) 默认不受整条更新影响: 无论文档里有没有给这些字段赋值,
	 * 服务端都会把索引里的原值带到新文档上; 只有索引里还没有这条文档时, 才用文档里给的值作为初值。
	 * 把 $resetCounters 设为 true 才按文档内容改写统计字段 (没给值的即被清空)。
	 * @param XSDocument $doc
	 * @param bool $add 是否为新增文档, 已有数据中不存在同一主键的其它数据
	 * @param bool $resetCounters 是否改写统计类型字段, 默认 false 即沿用原值 (1.6.0 起)
	 * @return XSIndex 返回自身对象以支持串接操作
	 */
	public function update(XSDocument $doc, $add = false, $resetCounters = false)
	{
		// before submit
		if ($doc->beforeSubmit($this) === false) {
			return $this;
		}

		// check primary key of document
		$fid = $this->xs->getFieldId();
		$key = $doc->f($fid);
		if ($key === null || $key === '') {
			throw new XSException('Missing value of primary key (FIELD:' . $fid . ')');
		}

		// request cmd
		$cmd = new XSCommand(XS_CMD_INDEX_REQUEST, XS_CMD_INDEX_REQUEST_ADD);
		if ($add !== true) {
			$cmd->arg1 = XS_CMD_INDEX_REQUEST_UPDATE;
			$cmd->arg2 = $fid->vno;
			// 主键词在索引里是小写的, 按原样去找会找不到旧文档 (含大写字母的主键每更新一次就多出一条)
			$cmd->buf = strtolower((string) $key);
		}
		$cmds = array($cmd);

		// document cmds
		foreach ($this->xs->getAllFields() as $field) /* @var $field XSFieldMeta */ {
			// counter: keep the old value on server side
			// 新增时也带上保留标记: 平滑重建期间服务端据此从当前库取回原值, 其它情况按给的值写
			if ($field->isCounter() && $resetCounters !== true) {
				if ($add !== true) {
					$this->requireValuesSupport();
				} elseif ($cmd->buf === '') {
					// 带上主键, 服务端才能在重建期间找到原文档
					$cmd->arg2 = $fid->vno;
					$cmd->buf = strtolower((string) $key);
				}
				$value = $doc->f($field);
				$cmds[] = new XSCommand(XS_CMD_DOC_VALUE, XS_CMD_VALUE_FLAG_NUMERIC | XS_CMD_VALUE_FLAG_KEEP,
					$field->vno, ($value === null || !is_numeric($value)) ? '' : (string) $value);
				continue;
			}
			if ($field->isCounter() && $doc->f($field) === null) {
				// 明确要求重写统计字段而文档里没给值: 发一个空值, 服务端才知道是要清掉而不是没提到
				$cmds[] = new XSCommand(XS_CMD_DOC_VALUE, XS_CMD_VALUE_FLAG_NUMERIC, $field->vno, '');
				continue;
			}
			// value
			if (($value = $doc->f($field)) !== null) {
				$varg = $field->isNumeric() ? XS_CMD_VALUE_FLAG_NUMERIC : 0;
				$value = $field->val($value);
				if (!$field->hasCustomTokenizer()) {
					// internal tokenizer
					$wdf = $field->weight | ($field->withPos() ? XS_CMD_INDEX_FLAG_WITHPOS : 0);
					if ($field->hasIndexMixed()) {
						$cmds[] = new XSCommand(XS_CMD_DOC_INDEX, $wdf, XSFieldScheme::MIXED_VNO, $value);
					}
					if ($field->hasIndexSelf()) {
						$wdf |= $field->isNumeric() ? 0 : XS_CMD_INDEX_FLAG_SAVEVALUE;
						$cmds[] = new XSCommand(XS_CMD_DOC_INDEX, $wdf, $field->vno, $value);
					}
					// add value
					if (!$field->hasIndexSelf() || $field->isNumeric()) {
						$cmds[] = new XSCommand(XS_CMD_DOC_VALUE, $varg, $field->vno, $value);
					}
				} else {
					// add index
					if ($field->hasIndex()) {
						$terms = $field->getCustomTokenizer()->getTokens($value, $doc);
						// self: [bool term, NOT weight, NOT stem, NOT pos]
						if ($field->hasIndexSelf()) {
							$wdf = $field->isBoolIndex() ? 1 : ($field->weight | XS_CMD_INDEX_FLAG_CHECKSTEM);
							foreach ($terms as $term) {
								if (strlen($term) > 200) {
									continue;
								}
								$term = strtolower($term);
								$cmds[] = new XSCommand(XS_CMD_DOC_TERM, $wdf, $field->vno, $term);
							}
						}
						// mixed: [use default tokenizer]
						if ($field->hasIndexMixed()) {
							$mtext = implode(' ', $terms);
							$cmds[] = new XSCommand(XS_CMD_DOC_INDEX, $field->weight, XSFieldScheme::MIXED_VNO, $mtext);
						}
					}
					// add value
					$cmds[] = new XSCommand(XS_CMD_DOC_VALUE, $varg, $field->vno, $value);
				}
			}
			// process add terms
			if (($terms = $doc->getAddTerms($field)) !== null) {
				// ignore weight for bool index
				$wdf1 = $field->isBoolIndex() ? 0 : XS_CMD_INDEX_FLAG_CHECKSTEM;
				foreach ($terms as $term => $wdf) {
					$term = strtolower($term);
					if (strlen($term) > 200) {
						continue;
					}
					$wdf2 = $field->isBoolIndex() ? 1 : $wdf * $field->weight;
					while ($wdf2 > XSFieldMeta::MAX_WDF) {
						$cmds[] = new XSCommand(XS_CMD_DOC_TERM, $wdf1 | XSFieldMeta::MAX_WDF, $field->vno, $term);
						$wdf2 -= XSFieldMeta::MAX_WDF;
					}
					$cmds[] = new XSCommand(XS_CMD_DOC_TERM, $wdf1 | $wdf2, $field->vno, $term);
				}
			}
			// process add text
			if (($text = $doc->getAddIndex($field)) !== null) {
				if (!$field->hasCustomTokenizer()) {
					$wdf = $field->weight | ($field->withPos() ? XS_CMD_INDEX_FLAG_WITHPOS : 0);
					$cmds[] = new XSCommand(XS_CMD_DOC_INDEX, $wdf, $field->vno, $text);
				} else {
					// NOT pos
					$wdf = $field->isBoolIndex() ? 1 : ($field->weight | XS_CMD_INDEX_FLAG_CHECKSTEM);
					$terms = $field->getCustomTokenizer()->getTokens($text, $doc);
					foreach ($terms as $term) {
						if (strlen($term) > 200) {
							continue;
						}
						$term = strtolower($term);
						$cmds[] = new XSCommand(XS_CMD_DOC_TERM, $wdf, $field->vno, $term);
					}
				}
			}
		}

		// submit cmd
		$cmds[] = new XSCommand(XS_CMD_INDEX_SUBMIT);

		// execute cmd
		if ($this->_bufSize > 0) {
			$this->appendBuffer(implode('', $cmds));
		} else {
			for ($i = 0; $i < count($cmds) - 1; $i++) {
				$this->execCommand($cmds[$i]);
			}
			$this->execCommand($cmds[$i], XS_CMD_OK_RQST_FINISHED);
		}

		// after submit
		$doc->afterSubmit($this);
		return $this;
	}

	/**
	 * 只修改已有文档的部分字段值, 文档的其它内容 (包括分词结果) 保持不变
	 * 比整条 {@link update} 快得多, 适合点击数、评分这类经常变化、用于排序的数值。
	 * 主键对应的文档不存在时服务端直接跳过; 同一批提交里对同一文档的多次修改会被服务端合并成一次写入。
	 * <pre>
	 * $index->updateFields('123', array('hits' => 4567, 'score' => 8.5));
	 * </pre>
	 * @param string $id 文档主键
	 * @param array $values 字段名 => 新值, 值为 null 或空串表示清除该字段的值
	 * @return XSIndex 返回自身对象以支持串接操作
	 * @throw XSException 字段不存在、是主键, 或带有索引 (只改值会让索引词与值不一致) 时抛出异常
	 * @since 1.6.0
	 */
	public function updateFields($id, array $values)
	{
		return $this->submitValues($id, $values, false);
	}

	/**
	 * 给已有文档的数值字段累加, 由服务端在原值上加, 不会因为并发或写入延迟而丢数
	 * 原来没有值的按 0 算; 增量可以是负数或小数。文档不存在时服务端直接跳过。
	 * 配合 {@link openBuffer} 批量提交时, 同一文档的多次累加会被服务端合并成一次写入。
	 * <pre>
	 * $index->incr('123', 'hits');           // hits + 1
	 * $index->incr('123', 'hits', 5);        // hits + 5
	 * $index->incr('123', array('hits' => 1, 'hits_week' => 1));
	 * </pre>
	 * @param string $id 文档主键
	 * @param string|array $field 字段名, 或 字段名 => 增量 的数组
	 * @param int|float $delta 增量, $field 为数组时忽略
	 * @return XSIndex 返回自身对象以支持串接操作
	 * @throw XSException 字段不存在、不是数值类型或带有索引时抛出异常
	 * @since 1.6.0
	 */
	public function incr($id, $field, $delta = 1)
	{
		$values = is_array($field) ? $field : array($field => $delta);
		if ($this->_bufSize > 0) {
			// 缓冲期间先在本地按 文档+字段 合并, 等其它操作进缓冲区或缓冲区提交前再一次性写出
			$this->checkValueFields($values, true);
			$this->requireValuesSupport();
			$id = (string) $id;
			foreach ($values as $name => $value) {
				if (!isset($this->_incr[$id][$name])) {
					$this->_incr[$id][$name] = $value;
				} else {
					$this->_incr[$id][$name] += $value;
				}
			}
			if (count($this->_incr) >= 20000) {
				$this->appendBuffer('');
			}
			return $this;
		}
		return $this->submitValues($id, $values, true);
	}

	/**
	 * 把某个字段在全部文档里的值清空 (整字段清零)
	 * 由服务端直接处理, 不需要提供主键; 只处理该字段有值的文档, 文档多时分批提交。
	 * 用于按周期清零的统计字段, 例如每周清空 hits_week。之后到达的累加照常从 0 开始加。
	 * 平滑重建期间执行只作用于已经进入新库的文档, 建议避开重建。
	 * @param string $field 字段名称, 必须是没有建索引的字段 (统计类型或 index = none)
	 * @return XSIndex 返回自身对象以支持串接操作
	 * @throw XSException 字段不可单独修改或服务端版本过低时抛出异常
	 * @since 1.6.0
	 */
	public function resetField($field)
	{
		return $this->submitFieldOp($field, null);
	}

	/**
	 * 用一个字段的值覆盖另一个字段 (整字段覆盖), 对全部文档生效
	 * 执行后每个文档的 $to 等于它自己的 $from; $from 没有值的文档, $to 被清空。
	 * 由服务端直接读写, 不经过客户端, 文档多时分批提交。
	 * 例如每周一用日统计覆盖周统计: $index->copyField('hits_day', 'hits_week');
	 * @param string $from 来源字段
	 * @param string $to 目标字段, 两个字段都必须没有建索引, 且同为数值型或同为非数值型
	 * @return XSIndex 返回自身对象以支持串接操作
	 * @throw XSException 字段不符合要求或服务端版本过低时抛出异常
	 * @since 1.6.0
	 */
	public function copyField($from, $to)
	{
		return $this->submitFieldOp($to, $from);
	}

	/**
	 * 提交整字段操作
	 * @param string $to 目标字段
	 * @param string $from 来源字段, null 表示清空目标字段
	 * @return XSIndex
	 */
	private function submitFieldOp($to, $from)
	{
		$this->checkValueFields($from === null ? array($to => 0) : array($to => 0, $from => 0), false);
		$dst = $this->xs->getField($to);
		$buf = '';
		if ($from !== null) {
			$src = $this->xs->getField($from);
			if ($src->vno == $dst->vno) {
				throw new XSException('Can not copy a field to itself (FIELD:' . $to . ')');
			}
			if ($src->isNumeric() !== $dst->isNumeric()) {
				throw new XSException('Fields to copy must be both numeric or both not (FROM:' . $from . ', TO:' . $to . ')');
			}
			$buf = (string) $src->vno;
		}
		$this->requireValuesSupport();
		$cmds = array(
			new XSCommand(XS_CMD_INDEX_REQUEST, XS_CMD_INDEX_REQUEST_FIELD, $dst->vno, $buf),
			new XSCommand(XS_CMD_INDEX_SUBMIT),
		);
		if ($this->_bufSize > 0) {
			$this->appendBuffer(implode('', $cmds));
		} else {
			if ($this->_incr) {
				$this->flushIncr();
			}
			$this->execCommand($cmds[0]);
			$this->execCommand($cmds[1], XS_CMD_OK_RQST_FINISHED);
		}
		return $this;
	}

	/**
	 * 确认服务端支持 "只改字段值" 和统计字段 (1.6.0 起)
	 * 旧版服务端会把这类请求当成新增文档, 所以每个连接在第一次用到时先核对一次版本
	 * @throw XSException 服务端版本过低时抛出异常
	 */
	private function requireValuesSupport()
	{
		if ($this->_valuesOk === null) {
			// 同步服务器 (addServer) 也会收到同样的请求, 一并核对
			// 全部核对完才记下结果: 中途出错 (超时, 断线) 时下次调用会重新核对
			$ok = true;
			foreach (array_merge(array(null), self::$_adds) as $srv) {
				$res = $srv === null ? parent::execCommand(XS_CMD_DEBUG, XS_CMD_OK_INFO)
					: $srv->execCommand(XS_CMD_DEBUG, XS_CMD_OK_INFO);
				if (!preg_match('/version:"(\d+(?:\.\d+)+)/', (string) $res->buf, $match)
					|| version_compare($match[1], '1.6.0', '<')) {
					$ok = false;
					break;
				}
			}
			$this->_valuesOk = $ok;
		}
		if ($this->_valuesOk !== true) {
			throw new XSException('Counter fields and updateFields()/incr() require xunsearch server 1.6.0 or later');
		}
	}

	/**
	 * 把缓冲期间合并的累加写进缓冲区
	 * 这里只往本地缓冲区追加, 不和服务端通讯 (缓冲区满了由调用方提交), 中途不会丢下还没写出的累加
	 */
	private function flushIncr()
	{
		foreach ($this->_incr as $id => $values) {
			$cmds = $this->buildValues($id, $values, true);
			if ($cmds !== null) {
				$this->_buf .= implode('', $cmds);
			}
			unset($this->_incr[$id]);
		}
	}

	/**
	 * 检查字段能否只改值
	 * @param array $values 字段名 => 值或增量
	 * @param bool $incr 是否为累加
	 * @throw XSException
	 */
	private function checkValueFields(array $values, $incr)
	{
		$fid = $this->xs->getFieldId();
		foreach ($values as $name => $value) {
			$field = $this->xs->getField($name);
			if ($field->vno == $fid->vno || $field->vno == XSFieldScheme::MIXED_VNO || $field->hasIndex()) {
				throw new XSException('Value of field (' . $name . ') can not be changed alone: it is indexed or special');
			}
			if ($incr && (!$field->isNumeric() || !is_numeric($value) || !is_finite((float) $value))) {
				throw new XSException('Only numeric field can be increased by a number (FIELD:' . $name . ')');
			}
		}
	}

	/**
	 * 组装并提交 "只改字段值" 的请求
	 * @param string $id 文档主键
	 * @param array $values 字段名 => 值或增量
	 * @param bool $incr 是否为累加
	 * @return XSIndex
	 */
	private function submitValues($id, array $values, $incr)
	{
		$this->checkValueFields($values, $incr);
		$this->requireValuesSupport();
		$cmds = $this->buildValues($id, $values, $incr);
		if ($cmds === null) {
			return $this;
		}
		if ($this->_bufSize > 0) {
			$this->appendBuffer(implode('', $cmds));
		} else {
			for ($i = 0; $i < count($cmds) - 1; $i++) {
				$this->execCommand($cmds[$i]);
			}
			$this->execCommand($cmds[$i], XS_CMD_OK_RQST_FINISHED);
		}
		return $this;
	}

	/**
	 * 组装 "只改字段值" 的请求指令 (不做检查, 不通讯)
	 * @param string $id 文档主键
	 * @param array $values 字段名 => 值或增量
	 * @param bool $incr 是否为累加
	 * @return array 指令列表, 没有要改的值时返回 null
	 */
	private function buildValues($id, array $values, $incr)
	{
		$fid = $this->xs->getFieldId();
		// 主键和 del() 一样转成索引里实际存的写法 (UTF-8, 小写)
		$id = strtolower(XS::convert((string) $id, 'UTF-8', $this->xs->getDefaultCharset()));
		if ($id === '') {
			throw new XSException('Missing value of primary key (FIELD:' . $fid . ')');
		}
		$cmds = array(new XSCommand(XS_CMD_INDEX_REQUEST, XS_CMD_INDEX_REQUEST_VALUES, $fid->vno, $id));
		foreach ($values as $name => $value) {
			$field = $this->xs->getField($name);
			$varg = $field->isNumeric() ? XS_CMD_VALUE_FLAG_NUMERIC : 0;
			if ($field->isCounter()) {
				// 让服务端记住这是统计字段: 不认识它的旧客户端整条更新时, 服务端照样保留原值
				$varg |= XS_CMD_VALUE_FLAG_KEEP;
			}
			if ($incr) {
				if ($value == 0) {
					continue;
				}
				$varg |= XS_CMD_VALUE_FLAG_INCR;
				$value = (string) $value;
			} else {
				$value = $value === null ? '' : $field->val($value);
			}
			$cmds[] = new XSCommand(XS_CMD_DOC_VALUE, $varg, $field->vno, (string) $value);
		}
		if (count($cmds) == 1) {
			return null;
		}
		$cmds[] = new XSCommand(XS_CMD_INDEX_SUBMIT);
		return $cmds;
	}

	/**
	 * 删除索引中的数据
	 * <pre>
	 * $index->del('123');	// 删除主键为 123 的记录
	 * $index->del(array('123', '789', '456')); // 删除主键为 123, 789, 456 的记录
	 * $index->del('abc', 'field'); // 删除字段 field 上带有索引词 abc 的所有记录
	 * $index->del(array('abc', 'def'), 'field'); // 删除字段 field 上带有索引词 abc 或 def 的所有记录
	 * </pre>	 
	 * @param mixed $term 单个主键或指定字段的索引词, 或多个组成的数组, 编码与 {@link xs} 默认字符集一致
	 * @param string $field 索引词所属的字段名称, 默认不指定则为主键字段 (类型为ID)
	 * @return XSIndex 返回自身对象以支持串接操作
	 */
	public function del($term, $field = null)
	{
		// get field
		$field = $field === null ? $this->xs->getFieldId() : $this->xs->getField($field);

		// get commands
		$cmds = array();
		$terms = is_array($term) ? array_unique($term) : array($term);
		$terms = XS::convert($terms, 'UTF-8', $this->xs->getDefaultCharset());
		foreach ($terms as $term) {
			$cmds[] = new XSCommand(XS_CMD_INDEX_REMOVE, 0, $field->vno, strtolower($term));
		}

		// combine multi commands into exdata
		if ($this->_bufSize > 0) {
			$this->appendBuffer(implode('', $cmds));
		} elseif (count($cmds) == 1) {
			$this->execCommand($cmds[0], XS_CMD_OK_RQST_FINISHED);
		} else {
			$cmd = array('cmd' => XS_CMD_INDEX_EXDATA, 'buf' => implode('', $cmds));
			$this->execCommand($cmd, XS_CMD_OK_RQST_FINISHED);
		}
		return $this;
	}

	/**
	 * 批量提交索引命令封包数据
	 * 把多个命令封包内容连续保存为文件或变量, 然后一次性提交以减少网络开销提升性能
	 * @param string $data 要提交的命令封包数据, 或存储命令封包的文件路径, 编码必须已经是 UTF-8
	 * @param bool $check_file 是否检测参数为文件的情况
	 * @return XSIndex 返回自身对象以支持串接操作
	 * @throw XSException 出错时抛出异常
	 */
	public function addExdata($data, $check_file = true)
	{
		if (strlen($data) < 255 && $check_file
				&& file_exists($data) && ($data = file_get_contents($data)) === false) {
			throw new XSException('Failed to read exdata from file');
		}

		// try to check allowed (BUG: check the first cmd only):
		// XS_CMD_IMPORT_HEADER, XS_CMD_INDEX_REQUEST, XS_CMD_INDEX_REMOVE, XS_CMD_INDEX_EXDATA
		$first = ord(substr($data, 0, 1));
		if ($first != XS_CMD_IMPORT_HEADER
				&& $first != XS_CMD_INDEX_REQUEST && $first != XS_CMD_INDEX_SYNONYMS
				&& $first != XS_CMD_INDEX_REMOVE && $first != XS_CMD_INDEX_EXDATA) {
			throw new XSException('Invalid start command of exdata (CMD:' . $first . ')');
		}

		// create cmd & execute it
		$cmd = array('cmd' => XS_CMD_INDEX_EXDATA, 'buf' => $data);
		$this->execCommand($cmd, XS_CMD_OK_RQST_FINISHED);
		return $this;
	}

	/**
	 * 添加同义词
	 * @param string $raw 需要同义的原词, 英文词汇支持用空格分开多个单词并强制被转换为小写
	 * @param string $synonym 同义词条, 最小语素, 勿带空格等分隔符
	 * @return XSIndex 返回自身对象以支持串接操作
	 * @throw XSException 出错时抛出异常
	 * @since 1.3.0
	 */
	public function addSynonym($raw, $synonym)
	{
		$raw = strval($raw);
		$synonym = strval($synonym);
		if ($raw !== '' && $synonym !== '') {
			$cmd = new XSCommand(XS_CMD_INDEX_SYNONYMS, XS_CMD_INDEX_SYNONYMS_ADD, 0, $raw, $synonym);
			if ($this->_bufSize > 0) {
				$this->appendBuffer(strval($cmd));
			} else {
				$this->execCommand($cmd, XS_CMD_OK_RQST_FINISHED);
			}
		}
		return $this;
	}

	/**
	 * 删除某个同义词
	 * @param string $raw 需要同义的原词, 英文词汇支持用空格分开多个单词并强制被转换为小写
	 * @param string $synonym 要删除的同义词条, 默认 null 表示删除原词下的所有同义词
	 * @return XSIndex 返回自身对象以支持串接操作
	 * @throw XSException 出错时抛出异常
	 * @since 1.3.0
	 */
	public function delSynonym($raw, $synonym = null)
	{
		$raw = strval($raw);
		$synonym = $synonym === null ? '' : strval($synonym);
		if ($raw !== '') {
			$cmd = new XSCommand(XS_CMD_INDEX_SYNONYMS, XS_CMD_INDEX_SYNONYMS_DEL, 0, $raw, $synonym);
			if ($this->_bufSize > 0) {
				$this->appendBuffer(strval($cmd));
			} else {
				$this->execCommand($cmd, XS_CMD_OK_RQST_FINISHED);
			}
		}
		return $this;
	}

	/**
	 * 设置当前索引库的分词复合等级
	 * 复合等级是 scws 分词粒度控制的一个重要参数, 是长词细分处理依据, 默认为 3, 值范围 0~15
	 * 注意: 这个设置仅直对当前索引库有效, 多次调用设置值被覆盖仅最后那次设置有效,
	 * 而且仅对设置之后提交的索引数据起作用, 如需对以前的索引数据生效请重建索引.
	 * @param int $level 要设置的分词复合等级
	 * @return XSIndex 返回自身对象以支持串接操作
	 * @since 1.4.7
	 * @throw XSException 出错时抛出异常
	 */
	public function setScwsMulti($level)
	{
		$level = intval($level);
		if ($level >= 0 && $level < 16) {
			$cmd = array('cmd' => XS_CMD_SEARCH_SCWS_SET, 'arg1' => XS_CMD_SCWS_SET_MULTI, 'arg2' => $level);
			$this->execCommand($cmd);
		}
		return $this;
	}

	/**
	 * 获取当前索引库的分词复合等级
	 * @return int 返回当前库的分词复合等级
	 * @see setScwsMulti
	 * @since 1.4.7
	 */
	public function getScwsMulti()
	{
		$cmd = array('cmd' => XS_CMD_SEARCH_SCWS_GET, 'arg1' => XS_CMD_SCWS_GET_MULTI);
		$res = $this->execCommand($cmd, XS_CMD_OK_INFO);
		return intval($res->buf);
	}

	/**
	 * 开启索引命令提交缓冲区
	 * 为优化网络性能, 有必要先将本地提交的 add/update/del 等索引变动指令缓存下来, 
	 * 当总大小达到参数指定的 size 时或调用 {@link closeBuffer} 时再真正提交到服务器
	 * 注意: 此举常用于需要大批量更新索引时, 此外重复调用本函数是无必要的
	 * @param int $size 缓冲区大小, 单位: MB 默认为 4MB
	 * @return XSIndex 返回自身对象以支持串接操作
	 */
	public function openBuffer($size = 4)
	{
		if ($this->_incr) {
			$this->flushIncr();
		}
		if ($this->_buf !== '') {
			$this->addExdata($this->_buf, false);
		}
		$this->_bufSize = intval($size) << 20;
		$this->_buf = '';
		return $this;
	}

	/**
	 * 提交所有指令并关闭缓冲区
	 * 若未曾打开缓冲区, 调用本方法是无意义的
	 * @return XSIndex 返回自身对象以支持串接操作
	 * @see openBuffer
	 */
	public function closeBuffer()
	{
		return $this->openBuffer(0);
	}

	/**
	 * 开始重建索引
	 * 此后所有的索引更新指令将写到临时库, 而不是当前搜索库, 重建完成后调用
	 * {@link endRebuild} 实现平滑重建索引, 重建过程仍可搜索旧的索引库,
	 * 如直接用 {@link clean} 清空数据, 则会导致重建过程搜索到不全的数据
	 * @return XSIndex 返回自身对象以支持串接操作
	 * @see endRebuild
	 */
	public function beginRebuild()
	{
		$this->execCommand(array('cmd' => XS_CMD_INDEX_REBUILD, 'arg1' => 0), XS_CMD_OK_DB_REBUILD);
		$this->_rebuild = true;
		return $this;
	}

	/**
	 * 完成并关闭重建索引
	 * 重建完成后调用, 用重建好的索引数据代替旧的索引数据
	 * @return XSIndex 返回自身对象以支持串接操作
	 * @see beginRebuild
	 */
	public function endRebuild()
	{
		if ($this->_rebuild === true) {
			$this->_rebuild = false;
			$this->execCommand(array('cmd' => XS_CMD_INDEX_REBUILD, 'arg1' => 1), XS_CMD_OK_DB_REBUILD);
		}
		return $this;
	}

	/**
	 * 中止索引重建
	 * 丢弃重建临时库的所有数据, 恢复成当前搜索库, 主要用于偶尔重建意外中止的情况
	 * @return XSIndex 返回自身对象以支持串接操作
	 * @see beginRebuild
	 * @since 1.3.4
	 */
	public function stopRebuild()
	{
		try {
			$this->execCommand(array('cmd' => XS_CMD_INDEX_REBUILD, 'arg1' => 2), XS_CMD_OK_DB_REBUILD);
			$this->_rebuild = false;
		} catch (XSException $e) {
			if ($e->getCode() !== XS_CMD_ERR_WRONGPLACE) {
				throw $e;
			}
		}
		return $this;
	}

	/**
	 * 更改存放索引数据的目录
	 * 默认索引数据保存到服务器上的 db 目录, 通过此方法修改数据目录名
	 * @param string $name 数据库名称
	 * @return XSIndex 返回自身对象以支持串接操作
	 */
	public function setDb($name)
	{
		$this->execCommand(array('cmd' => XS_CMD_INDEX_SET_DB, 'buf' => $name), XS_CMD_OK_DB_CHANGED);
		return $this;
	}

	/**
	 * 强制刷新服务端当前项目的搜索日志
	 * @return bool 刷新成功返回 true, 失败则返回 false
	 */
	public function flushLogging()
	{
		try {
			$this->execCommand(XS_CMD_FLUSH_LOGGING, XS_CMD_OK_LOG_FLUSHED);
		} catch (XSException $e) {
			if ($e->getCode() === XS_CMD_ERR_BUSY) {
				return false;
			}
			throw $e;
		}
		return true;
	}

	/**
	 * 强制刷新服务端的当前库的索引缓存
	 * @return bool 刷新成功返回 true, 失败则返回 false
	 */
	public function flushIndex()
	{
		try {
			$this->execCommand(XS_CMD_INDEX_COMMIT, XS_CMD_OK_DB_COMMITED);
		} catch (XSException $e) {
			if ($e->getCode() === XS_CMD_ERR_BUSY || $e->getCode() === XS_CMD_ERR_RUNNING) {
				return false;
			}
			throw $e;
		}
		return true;
	}

	/**
	 * 获取自定义词典内容
	 * @return string 自定义词库内容
	 * @throw XSException 出错时抛出异常
	 */
	public function getCustomDict()
	{
		$res = $this->execCommand(XS_CMD_INDEX_USER_DICT, XS_CMD_OK_INFO);
		return $res->buf;
	}

	/**
	 * 设置自定义词典内容
	 * @param string $content 新的词典内容
	 * @throw XSException 出错时抛出异常
	 */
	public function setCustomDict($content)
	{
		$cmd = array('cmd' => XS_CMD_INDEX_USER_DICT, 'arg1' => 1, 'buf' => $content);
		$this->execCommand($cmd, XS_CMD_OK_DICT_SAVED);
	}

	/**
	 * 关闭索引服务端连接
	 */
	#[\Override]
	public function close(bool $ioerr = false): void
	{
		$this->closeBuffer();
		parent::close($ioerr);
	}

	/**
	 * 追加缓冲区命令数据
	 * 若增加后的数据长度达到缓冲区最大值则触发一次服务器提交.
	 * @param string $buf 命令封包数据
	 */
	private function appendBuffer($buf)
	{
		if ($this->_incr) {
			// 先把之前合并的累加写出, 保证它们排在本次操作之前
			$this->flushIncr();
		}
		$this->_buf .= $buf;
		if (strlen($this->_buf) >= $this->_bufSize) {
			$this->addExdata($this->_buf, false);
			$this->_buf = '';
		}
	}

	/**
	 * 析构函数
	 * 在此自动关闭开启的 rebuild
	 */
	public function __destruct()
	{
		if ($this->_rebuild === true) {
			try {
				$this->endRebuild();
			} catch (Exception $e) {
				
			}
		}
		foreach (self::$_adds as $srv) {
			$srv->close();
		}
		self::$_adds = array();
		parent::__destruct();
	}
}
