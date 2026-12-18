<?php
/**
 * XSServer 类定义文件
 *
 * 本文件要求 PHP 8.1 及以上版本, 用到的语言特性仅限 8.0 就有的:
 * 构造器属性提升、match、联合类型、mixed 与 static 返回类型.
 * 请勿使用更新的语法 (枚举、readonly、类型化类常量、属性钩子、管道操作符等), 以免在较早的 8.x 上无法解析;
 * #[\Override]、#[\NoDiscard] 这类注解在不认识它们的版本上会被忽略, 可以保留.
 *
 * @author hightman
 * @link http://www.xunsearch.com/
 * @copyright Copyright &copy; 2011 HangZhou YunSheng Network Technology Co., Ltd.
 * @license http://www.xunsearch.com/license/
 * @version $Id$
 */

/**
 * XSCommand 命令对象
 * 是与服务端交互的最基本单位, 命令对象可自动转换为通讯字符串,
 * 命令结构参见 C 代码中的 struct xs_cmd 定义, 头部长度为 8字节.
 *
 * @author hightman <hightman@twomice.net>
 * @version 1.0.0
 * @package XS
 */
class XSCommand extends XSComponent implements Stringable
{
	/**
	 * 封包头部长度及其 pack/unpack 格式
	 */
	public const HEADER_SIZE = 8;
	public const HEADER_PACK = 'CCCCI';
	public const HEADER_UNPACK = 'Ccmd/Carg1/Carg2/Cblen1/Iblen';

	/**
	 * @var int 命令代码
	 * 通常是预定义常量 XS_CMD_xxx, 取值范围 0~255
	 */
	public int $cmd = XS_CMD_NONE;

	/**
	 * @var int 参数1
	 * 取值范围 0~255, 具体含义根据不同的 CMD 而变化
	 */
	public int $arg1 = 0;

	/**
	 * @var int 参数2
	 * 取值范围 0~255, 常用于存储 value no, 具体参照不同 CMD 而确定
	 */
	public int $arg2 = 0;

	/**
	 * @var string 主数据内容, 最长 2GB
	 */
	public string $buf = '';

	/**
	 * @var string 辅数据内容, 最长 255字节
	 */
	public string $buf1 = '';

	/**
	 * 构造函数
	 * @param int|array $cmd 命令类型或命令数组
	 *        当类型为 int 表示命令代码, 范围是 1~255, 参见 xs_cmd.inc.php 里的定义
	 *        当类型为 array 时忽略其它参数, 可包含 cmd, arg1, arg2, arg, buf, buf1 这些键值
	 * @param int $arg1 参数1, 其值为 0~255, 具体含义视不同 CMD 而确定
	 * @param int $arg2 参数2, 其值为 0~255, 具体含义视不同 CMD 而确定, 常用于存储 value no
	 * @param string $buf 字符串内容, 最大长度为 2GB
	 * @param string $buf1 字符串内容1, 最大长度为 255字节
	 */
	public function __construct(int|array $cmd, mixed $arg1 = 0, mixed $arg2 = 0, mixed $buf = '', mixed $buf1 = '')
	{
		// 数值/字符串参数一律显式转换: 调用方历来会传入数字、null 等松散类型
		if (!is_array($cmd)) {
			$cmd = ['cmd' => $cmd, 'arg1' => $arg1, 'arg2' => $arg2, 'buf' => $buf, 'buf1' => $buf1];
		}
		foreach ($cmd as $key => $value) {
			match ($key) {
				'cmd', 'arg1', 'arg2' => $this->$key = (int) $value,
				'arg' => $this->setArg((int) $value),
				'buf', 'buf1' => $this->$key = (string) $value,
				default => null, // 忽略 blen, blen1 等未知键
			};
		}
	}

	/**
	 * 转换为封包字符串
	 * @return string 用于服务端交互的字符串
	 */
	#[\Override]
	public function __toString(): string
	{
		if (strlen($this->buf1) > 0xff) {
			$this->buf1 = substr($this->buf1, 0, 0xff);
		}
		return pack(self::HEADER_PACK, $this->cmd, $this->arg1, $this->arg2, strlen($this->buf1), strlen($this->buf))
			. $this->buf . $this->buf1;
	}

	/**
	 * 获取属性 arg 的值
	 * @return int 参数值
	 */
	public function getArg(): int
	{
		return ($this->arg1 << 8) | $this->arg2;
	}

	/**
	 * 设置属性 arg 的值
	 * @param int $arg 参数值
	 */
	public function setArg(int $arg): void
	{
		$this->arg1 = ($arg >> 8) & 0xff;
		$this->arg2 = $arg & 0xff;
	}
}

/**
 * 服务端连接地址的类型
 *
 * @package XS
 */
final class XSEndpointType
{
	/** host:port 或纯端口号 */
	public const Tcp = 'tcp';
	/** 本地套接字路径 */
	public const Unix = 'unix';
	/** file:// 开头, 只写的本地文件, 用于保存索引交换数据 */
	public const File = 'file';
}

/**
 * 解析后的服务端连接地址 (不可变)
 *
 * @package XS
 */
final class XSEndpoint implements Stringable
{
	/**
	 * @param string $type 地址类型, XSEndpointType 中的常量之一
	 */
	public function __construct(
		public string $type,
		public string $host,
		public int $port = -1,
	) {
	}

	/**
	 * 解析连接参数
	 * @param int|string $conn 支持: <端口号|host:port|本地套接字路径|file://本地文件>
	 */
	public static function parse(int|string $conn): self
	{
		$conn = (string) $conn;
		return match (true) {
			is_numeric($conn) => new self(XSEndpointType::Tcp, 'localhost', (int) $conn),
			str_starts_with($conn, 'file://') => new self(XSEndpointType::File, substr($conn, 7)),
			str_contains($conn, ':') => new self(
				XSEndpointType::Tcp,
				substr($conn, 0, strpos($conn, ':')),
				(int) substr($conn, strpos($conn, ':') + 1),
			),
			default => new self(XSEndpointType::Unix, 'unix://' . $conn),
		};
	}

	/**
	 * @return string 连接字符串
	 */
	#[\Override]
	public function __toString(): string
	{
		return match ($this->type) {
			XSEndpointType::Tcp => $this->host . ':' . $this->port,
			XSEndpointType::Unix => $this->host,
			XSEndpointType::File => 'file://' . $this->host,
		};
	}
}

/**
 * XSServer 服务器操作对象
 * 同时兼容于 indexd, searchd, 所有交互均采用 {@link XSCommand} 对象
 *
 * @property string $project 当前使用的项目名
 * @property-read bool $connected 连接当前是否可用
 * @property-write int $timeout 服务端IO超时秒数, 默认为 5秒
 * @author hightman <hightman@twomice.net>
 * @version 1.0.0
 * @package XS
 */
class XSServer extends XSComponent
{
	/**
	 * 连接标志定义(常量)
	 */
	public const FILE = 0x01;
	public const BROKEN = 0x02;

	/**
	 * 建立连接的超时秒数, 以及读写超时秒数的默认值与上限
	 */
	protected const CONNECT_TIMEOUT = 5;
	protected const IO_TIMEOUT = 30;
	protected const IO_TIMEOUT_MAX = 86400;

	/**
	 * @var resource|null 连接资源 (资源类型无法声明, 故为 mixed)
	 */
	protected mixed $_sock = null;
	protected int|string|null $_conn = null;
	protected int $_flag = 0;
	protected ?string $_project = null;
	protected string $_sendBuffer = '';

	/**
	 * @var bool 当前连接是否为长连接 (pfsockopen), 关闭时可能被保留给本进程的下一个请求
	 */
	protected bool $_persistent = false;

	/**
	 * @var bool 本对象是否已放弃长连接 (复用失败后置位, 之后只用普通连接)
	 */
	private bool $_persistentOff = false;

	/**
	 * @var array<string,true> 本进程内正被某个对象占用的长连接地址
	 * 同一地址的长连接在进程内只有一条, 不能被两个对象同时使用
	 */
	private static array $_persistentInUse = [];

	/**
	 * 连接当前是否可用, 也可以通过只读属性 connected 访问
	 * @return bool
	 */
	public function getConnected(): bool
	{
		return $this->_sock !== null && !($this->_flag & self::BROKEN);
	}

	/**
	 * 构造函数, 打开连接
	 * @param int|string|null $conn 服务端连接参数
	 * @param XS|null $xs 需要捆绑的 xs 对象
	 */
	public function __construct(int|string|null $conn = null, public ?XS $xs = null)
	{
		if ($conn !== null) {
			$this->open($conn);
		}
	}

	/**
	 * 析构函数, 关闭连接
	 */
	public function __destruct()
	{
		$this->xs = null;
		$this->close();
	}

	/**
	 * 打开服务端连接
	 * 如果已关联 XS 对象, 则会同时切换至相应的项目名称
	 * @param int|string $conn 服务端连接参数, 支持: <端口号|host:port|本地套接字路径>
	 */
	public function open(int|string $conn): void
	{
		$this->close();
		$this->_conn = $conn;
		$this->_flag = self::BROKEN;
		$this->_sendBuffer = '';
		$this->_project = null;
		$this->connect();
		$this->_flag ^= self::BROKEN;
		try {
			$this->handshake();
		} catch (XSException $e) {
			if (!$this->_persistent) {
				throw $e;
			}
			// 复用的长连接状态不可信: 彻底关闭, 改用全新的普通连接重来一次
			$this->close(true);
			$this->_persistentOff = true;
			$this->open($conn);
		}
	}

	/**
	 * 连接建立后的握手, 默认只切换到关联 XS 对象的项目
	 * @throw XSException 握手失败时抛出异常, 若当前是长连接则会自动改用普通连接重试
	 */
	protected function handshake(): void
	{
		if ($this->xs instanceof XS) {
			$this->setProject($this->xs->getName());
		}
	}

	/**
	 * 长连接在服务端的空闲保留秒数, 返回 0 表示不使用长连接
	 * 默认不使用, 由了解服务端状态如何复位的子类决定是否开启
	 */
	protected function persistentIdle(): int
	{
		return 0;
	}

	/**
	 * 把长连接复位到可供下个请求复用的状态
	 * @return bool 成功返回 true, 连接将被保留; 返回 false 则照常关闭
	 */
	protected function park(): bool
	{
		return false;
	}

	/**
	 * 重新打开连接
	 * 仅应用于曾经成功打开的连并且异常关闭了
	 * @param bool $force 是否强制重新连接, 默认为否
	 * @return static 返回自己, 以便串接操作
	 */
	public function reopen(bool $force = false): static
	{
		if ($this->_flag & self::BROKEN || $force === true) {
			$this->open($this->_conn);
		}
		return $this;
	}

	/**
	 * 关闭连接
	 * 附带发送发送 quit 命令
	 * @param bool $ioerr 关闭调用是否由于 IO 错误引起的, 以免发送 quit 指令
	 */
	public function close(bool $ioerr = false): void
	{
		if (!$this->getConnected()) {
			return;
		}
		if ($this->_persistent && !$ioerr) {
			// park() 内部读写失败时会以 $ioerr = true 重入本方法完成关闭
			if ($this->park() && $this->getConnected()) {
				// 保留连接: 只解除本对象与它的关联, 不关闭
				$this->detach();
				return;
			}
			if (!$this->getConnected()) {
				return;
			}
		}
		if (!$ioerr && $this->_sendBuffer !== '') {
			$this->write($this->_sendBuffer);
			$this->_sendBuffer = '';
		}
		if (!$ioerr && !($this->_flag & self::FILE)) {
			// 对端可能已经断开, 这只是礼貌性通知, 失败无妨
			@fwrite($this->_sock, (string) new XSCommand(XS_CMD_QUIT));
		}
		fclose($this->_sock);
		$this->detach();
	}

	/**
	 * 解除本对象与连接资源的关联, 并标记为已断开
	 */
	private function detach(): void
	{
		if ($this->_persistent) {
			unset(self::$_persistentInUse[$this->getConnString()]);
			$this->_persistent = false;
		}
		$this->_sock = null;
		$this->_sendBuffer = '';
		$this->_flag |= self::BROKEN;
	}

	/**
	 * @return string 连接字符串
	 */
	public function getConnString(): string
	{
		return $this->_conn === null ? '' : (string) XSEndpoint::parse($this->_conn);
	}

	/**
	 * 获取连接资源描述符
	 * @return resource|null 连接标识, 仅用于内部测试等目的
	 */
	public function getSocket(): mixed
	{
		return $this->_sock;
	}

	/**
	 * 获取当前项目名称
	 * @return string|null 项目名称
	 */
	public function getProject(): ?string
	{
		return $this->_project;
	}

	/**
	 * 设置当前项目
	 * @param string $name 项目名称
	 * @param string $home 项目在服务器上的目录路径, 可选参数(不得超过255字节).
	 */
	public function setProject(string $name, string $home = ''): void
	{
		if ($name !== $this->_project) {
			$this->execCommand(['cmd' => XS_CMD_USE, 'buf' => $name, 'buf1' => $home], XS_CMD_OK_PROJECT);
			$this->_project = $name;
		}
	}

	/**
	 * 设置服务端超时秒数
	 * @param int $sec 秒数, 设为 0则永不超时直到客户端主动关闭 (协议上限 65535)
	 */
	public function setTimeout(int $sec): void
	{
		$this->execCommand(['cmd' => XS_CMD_TIMEOUT, 'arg' => max(0, min($sec, 0xffff))], XS_CMD_OK_TIMEOUT_SET);
	}

	/**
	 * 执行服务端指令并获取返回值
	 * @param XSCommand|array|int $cmd 要提交的指令, 若不是 XSCommand 实例则作为构造函数的第一参数创建对象
	 * @param int $res_arg 要求的响应参数, 默认为 XS_CMD_NONE 即不检测, 若检测结果不符
	 *        则认为命令调用失败, 抛出异常
	 * @param int $res_cmd 要求的响应指令, 默认为 XS_CMD_OK 即要求结果必须正确.
	 * @return XSCommand|true 若无需要检测结果则返回 true, 其它返回响应的 XSCommand 对象
	 * @throw XSException 操作失败或响应命令不正确时抛出异常
	 */
	public function execCommand(XSCommand|array|int $cmd, int $res_arg = XS_CMD_NONE, int $res_cmd = XS_CMD_OK): XSCommand|bool
	{
		// create command object
		if (!$cmd instanceof XSCommand) {
			$cmd = new XSCommand($cmd);
		}

		// just cache the cmd for those need not answer
		if ($cmd->cmd & 0x80) {
			$this->_sendBuffer .= $cmd;
			return true;
		}

		// send cmd to server
		$buf = $this->_sendBuffer . $cmd;
		$this->_sendBuffer = '';
		$this->write($buf);

		// return true directly for local file
		if ($this->_flag & self::FILE) {
			return true;
		}

		// got the respond
		$res = $this->getRespond();

		// check respond
		if ($res->cmd === XS_CMD_ERR && $res_cmd != XS_CMD_ERR) {
			throw new XSException($res->buf, $res->getArg());
		}
		// got unexpected respond command
		if ($res->cmd != $res_cmd || ($res_arg != XS_CMD_NONE && $res->getArg() != $res_arg)) {
			throw new XSException('Unexpected respond {CMD:' . $res->cmd . ', ARG:' . $res->getArg() . '}');
		}
		return $res;
	}

	/**
	 * 往服务器直接发送指令 (无缓存)
	 * @param XSCommand|array|int $cmd 要提交的指令, 支持 XSCommand 实例或 cmd 构造函数的第一参数
	 * @throw XSException 失败时抛出异常
	 */
	public function sendCommand(XSCommand|array|int $cmd): void
	{
		if (!$cmd instanceof XSCommand) {
			$cmd = new XSCommand($cmd);
		}
		$this->write((string) $cmd);
	}

	/**
	 * 从服务器读取响应指令
	 * @return XSCommand 成功返回响应指令
	 * @throw XSException 失败时抛出异常
	 */
	#[\NoDiscard('响应不读走的话, 后续指令会读到错位的数据')]
	public function getRespond(): XSCommand
	{
		// read data from server
		$hdr = unpack(XSCommand::HEADER_UNPACK, $this->read(XSCommand::HEADER_SIZE));
		$res = new XSCommand($hdr);
		$res->buf = $this->read($hdr['blen']);
		$res->buf1 = $this->read($hdr['blen1']);
		return $res;
	}

	/**
	 * 判断服务端是否有可读数据
	 * 用于某些特别情况在 {@link getRespond} 前先调用和判断, 以免阻塞
	 * @return bool 如果有返回 true, 否则返回 false
	 */
	public function hasRespond(): bool
	{
		// check socket
		if (!$this->getConnected() || $this->_flag & self::FILE) {
			return false;
		}
		$wfds = $xfds = [];
		$rfds = [$this->_sock];
		return stream_select($rfds, $wfds, $xfds, 0, 0) > 0;
	}

	/**
	 * 写入数据
	 * @param string $buf 要写入的字符串
	 * @param int $len 要写入的长度, 默认为字符串长度
	 * @throw XSException 失败时抛出异常
	 */
	protected function write(string $buf, int $len = 0): void
	{
		// quick return for empty buf
		$size = $len > 0 ? min($len, strlen($buf)) : strlen($buf);
		if ($size === 0) {
			return;
		}

		// loop to send data
		$this->check();
		for ($left = $size; $left > 0; $left -= $bytes) {
			// 对端断开时 fwrite 会附带 E_NOTICE, 这里统一按返回值处理
			$bytes = @fwrite($this->_sock, $buf, $left);
			if ($bytes === false || $bytes === 0) {
				$this->failIo('send the data to', $size - $left, $size);
			}
			$buf = substr($buf, $bytes);
		}
	}

	/**
	 * 读取数据
	 * @param int $len 要读入的长度
	 * @return string 成功时返回读到的字符串
	 * @throw XSException 失败时抛出异常
	 */
	protected function read(int $len): string
	{
		// quick return for zero size
		if ($len <= 0) {
			return '';
		}

		// loop to recv data
		$this->check();
		for ($buf = '', $left = $len; $left > 0; $left -= strlen($bytes)) {
			$bytes = @fread($this->_sock, $left);
			if ($bytes === false || $bytes === '') {
				$this->failIo('recv the data from', $len - $left, $len);
			}
			$buf .= $bytes;
		}
		return $buf;
	}

	/**
	 * 检测服务端的连接情况
	 * @throw XSException 连接不可用时抛出异常
	 */
	protected function check(): void
	{
		if ($this->_sock === null) {
			throw new XSException('No server connection');
		}
		if ($this->_flag & self::BROKEN) {
			throw new XSException('Broken server connection');
		}
	}

	/**
	 * 连接服务端
	 * @throw XSException 无法连接时抛出异常
	 */
	protected function connect(): void
	{
		$ep = XSEndpoint::parse($this->_conn);
		if ($ep->type === XSEndpointType::File) {
			// write-only for saving index exchangable data to file
			// NOTE: this will cause file content be turncated
			if (($sock = @fopen($ep->host, 'wb')) === false) {
				throw new XSException('Failed to open local file for writing: `' . $ep->host . '\'');
			}
			$this->_flag |= self::FILE;
			$this->_sock = $sock;
			return;
		}
		// 长连接按地址在进程内唯一, 已被其它对象占用时退回普通连接
		$key = (string) $ep;
		$persistent = !$this->_persistentOff && !isset(self::$_persistentInUse[$key]) && $this->persistentIdle() > 0;
		$open = $persistent ? 'pfsockopen' : 'fsockopen';
		if (($sock = @$open($ep->host, $ep->port, $errno, $error, self::CONNECT_TIMEOUT)) === false) {
			throw new XSException($error . '(C#' . $errno . ', ' . $ep->host . ':' . $ep->port . ')');
		}
		if ($persistent) {
			self::$_persistentInUse[$key] = true;
			$this->_persistent = true;
		}

		// set socket options: 比脚本执行时限早 1 秒超时, 但至少 1 秒 (0 会导致读写立刻超时)
		$limit = (int) ini_get('max_execution_time');
		$timeout = $limit > 0 ? max(1, min($limit - 1, self::IO_TIMEOUT_MAX)) : self::IO_TIMEOUT;
		stream_set_blocking($sock, true);
		stream_set_timeout($sock, $timeout);
		$this->_sock = $sock;
	}

	/**
	 * 读写失败的统一出口: 关闭连接并抛出异常
	 * @param string $action 动作描述, 用于拼接出错信息
	 * @param int $done 已完成的字节数
	 * @param int $size 应完成的字节数
	 * @throw XSException
	 */
	private function failIo(string $action, int $done, int $size): void
	{
		$meta = stream_get_meta_data($this->_sock);
		$this->close(true);
		$reason = match (true) {
			$meta['timed_out'] => 'timeout',
			$meta['eof'] => 'closed',
			default => 'unknown',
		};
		throw new XSException("Failed to $action server completely (SIZE:$done/$size, REASON:$reason)");
	}
}
