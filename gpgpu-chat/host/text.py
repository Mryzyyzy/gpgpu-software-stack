"""冻结模型的文字适配；仅模板、tokenizer和字节解码，不导入CPU参考模型。

Qwen使用ByteLevel BPE。token是字节片段而非Unicode字符，因此不能把
decode([id])逐个拼接。这里只复用其token词表的可逆字节表示，分词仍由
官方AutoTokenizer执行；增量UTF-8解码最终与完整decode互验。
"""
import codecs
import hashlib
from importlib import metadata
import json
from pathlib import Path
import struct


def sha(path):
    h = hashlib.sha256()
    with Path(path).open('rb') as f:
        for data in iter(lambda: f.read(4 << 20), b''):
            h.update(data)
    return h.hexdigest()


class ModelText:
    def __init__(self, manifest, verify_weights=False):
        self.path = Path(manifest).resolve()
        raw = self.path.read_bytes()
        self.spec = json.loads(raw)
        required={'model_id','revision','context','vocab','stop_ids','precision','files',
                  'metadata_sha256','chat_template_sha256'}
        if (not isinstance(self.spec,dict) or self.spec.get('format') != 'gpgpu-chat-model-v1' or
                not required<=self.spec.keys()):
            raise ValueError('不支持的聊天清单')
        if self.spec['model_id'] != 'Qwen/Qwen2.5-0.5B-Instruct':
            raise ValueError('未支持的模型，不能仅更改model_id绕过架构验证')
        # 信任锚在源码仓库，不能让build缓存同时改文件及自报SHA就冒充模型。
        registry_path = Path(__file__).resolve().parents[2] / 'gpgpu-llm/config/chat-model-assets-v1.json'
        registry = json.loads(registry_path.read_text())
        entry = registry['profiles'].get(self.spec.get('precision'))
        if (entry is None or self.spec['revision'] != registry['revision'] or
                hashlib.sha256(raw).hexdigest() != entry['manifest_sha256']):
            raise ValueError('聊天清单与冻结资产索引不符')
        source_lock=registry_path.parent/'qwen2.5-0.5b-instruct-v1.json'
        if sha(source_lock)!=self.spec['source_lock_sha256']:
            raise ValueError('源锁已改变，请核对阶段6资产身份')
        versions=json.loads(source_lock.read_text())['reference']
        # 相同词表/模板还需要相同解释器库行为。这里只查安装元数据，
        # 不为了校验版本而导入torch或CPU模型；文本入口用两项即可。
        for package in ('transformers','tokenizers'):
            try:actual=metadata.version(package)
            except metadata.PackageNotFoundError as error:
                raise ValueError('缺少文字依赖：'+package) from error
            if actual!=versions[package]:
                raise ValueError(f'{package}版本不符，请使用冻结的reference-venv')
        self.directory = self.path.parent
        self.stop_ids = tuple(self.spec['stop_ids'])
        if self.stop_ids != (151645, 151643) or self.spec['context'] != 256:
            raise ValueError('模型stop/context与冻结profile不符')
        for name, item in self.spec['files'].items():
            p = (self.directory / name).resolve()
            if not p.is_relative_to(self.directory) or not p.is_file():
                raise ValueError('清单文件越界/缺失')
            if p.stat().st_size != item['bytes']:
                raise ValueError('资产长度不符：' + name)
            # 日常host只用tokenizer；完整权重校验由launcher启动前和guest
            # 初次装载执行，避免每次输入问题重复读取近1GiB权重。
            if (verify_weights or name != 'model.gpq') and sha(p) != item['sha256']:
                raise ValueError('资产摘要不符：' + name)
        self.boot = (b'GCHATM1\0' + struct.pack('<4I2I', 1, 256, 151936, 2, *self.stop_ids) +
                     hashlib.sha256(raw).digest() + bytes.fromhex(self.spec['metadata_sha256']) +
                     bytes.fromhex(self.spec['files']['model.gpq']['sha256']))
        if (self.directory / 'chat-model.bin').read_bytes() != self.boot:
            raise ValueError('启动文件与JSON清单不符')
        # 握手摘要覆盖完整boot，包括EOS与context，不能只核对JSON摘要字段。
        self.identity = hashlib.sha256(self.boot).digest()
        if self.identity.hex() != entry['boot_sha256']:
            raise ValueError('启动文件摘要与冻结索引不符')
        from transformers import AutoTokenizer
        self.tokenizer = AutoTokenizer.from_pretrained(self.directory, local_files_only=True,
                                                       trust_remote_code=False)
        template = self.tokenizer.chat_template
        if hashlib.sha256(template.encode()).hexdigest() != self.spec['chat_template_sha256']:
            raise ValueError('聊天模板摘要不符')
        backend = json.loads(self.tokenizer.backend_tokenizer.to_str())
        if backend.get('decoder', {}).get('type') != 'ByteLevel':
            raise ValueError('尚未支持此增量decoder')
        # 与ByteLevel tokenizer的256字节可逆映射一致，不重新实现BPE。
        # 基本可见字符保留原码点，其余字节依次映射到U+0100之后。
        base = list(range(33, 127)) + list(range(161, 173)) + list(range(174, 256))
        extras = [b for b in range(256) if b not in base]
        self.byte_decoder = {chr(c): b for b, c in zip(base + extras, base + list(range(256, 256+len(extras))))}
        self.special = set(self.tokenizer.all_special_ids)

    def encode(self, messages):
        if not messages or any(m.get('role') not in ('system', 'user', 'assistant') or
                               not isinstance(m.get('content'), str) for m in messages):
            raise ValueError('消息角色/文字非法')
        return list(self.tokenizer.apply_chat_template(messages, tokenize=True,
                                                       add_generation_prompt=True))

    def decode(self, ids):
        return self.tokenizer.decode(ids, skip_special_tokens=True,
                                     clean_up_tokenization_spaces=False)

    def stream(self):
        return TextStream(self)


class TextStream:
    def __init__(self, model):
        self.model = model
        self.decoder = codecs.getincrementaldecoder('utf-8')(errors='replace')

    def put(self, token):
        if not 0 <= token < 151936:
            raise ValueError('设备返回词表外token')
        if token in self.model.special:
            return ''
        value = self.model.tokenizer.convert_ids_to_tokens(token)
        if value is None:
            raise ValueError('设备返回了tokenizer未定义的ID')
        data = bytes(self.model.byte_decoder[c] for c in value)
        return self.decoder.decode(data, final=False)

    def finish(self):
        return self.decoder.decode(b'', final=True)
