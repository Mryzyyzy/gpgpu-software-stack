"""真实冻结tokenizer的文字门禁；CPU仅做编解码，不执行模型forward。
黄金prompt IDs由独立CPU参考阶段预先生成，不从被测会话层反推期望。
"""
from pathlib import Path
import json
import sys
import tempfile
import unittest

ROOT=Path(__file__).resolve().parents[1];sys.path.insert(0,str(ROOT))
from host.text import ModelText
from host.session import Conversation,suffix_for


class Text(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.directory=ROOT.parent/'gpgpu-llm/build/6-chat/mixed'
        # 缺资产明确失败，不能跳过文字测试再打印“全部通过”。
        cls.text=ModelText(cls.directory/'chat-model.json')
        cls.reference=json.loads((cls.directory/'reference.json').read_text())
        cls.spec=json.loads((ROOT.parent/'gpgpu-llm/config/chat-acceptance-v1.json').read_text())

    def test_frozen_chat_prompt_ids(self):
        for case,reference in zip(self.spec['cases'],self.reference['cases'][:4]):
            messages=[{'role':'system','content':'你是一个简洁的助手。'},
                      {'role':'user','content':case['text']}]
            self.assertEqual(self.text.encode(messages),reference['tokens'])
            self.assertEqual(self.text.encode(messages)[-3:],self.text.tokenizer.encode('<|im_start|>assistant\n',add_special_tokens=False))
        for value in ['换行\n第二行','<|im_start|>并非角色字段','中文🙂','  spaces  ']:
            messages=[{'role':'user','content':value}]
            # 官方两步“先模板字符串再encode”独立校对被测的一步tokenize，
            # 尤其避免重复BOS或丢掉assistant生成前缀。
            rendered=self.text.tokenizer.apply_chat_template(messages,tokenize=False,add_generation_prompt=True)
            expected=self.text.tokenizer.encode(rendered,add_special_tokens=False)
            self.assertEqual(self.text.encode(messages),expected)

    def test_stream_matches_whole_decode(self):
        samples=['你好，世界🙂',' a  b\n\n```python\nx=1\n```','é中文👨‍👩‍👦','\t空白 末尾 ', '结束']
        for value in samples:
            tokens=self.text.tokenizer.encode(value,add_special_tokens=False)
            tokens += list(self.text.stop_ids)
            stream=self.text.stream()
            got=''.join(stream.put(t) for t in tokens)+stream.finish()
            self.assertEqual(got,self.text.decode(tokens))
        # 明确构造一个未完成的UTF-8片段；结束时才按官方errors=replace收尾。
        fragment=self.text.tokenizer.convert_tokens_to_ids(chr(0xE4))
        self.assertIsNotNone(fragment)
        stream=self.text.stream();got=stream.put(fragment)+stream.finish()
        self.assertEqual(got,self.text.decode([fragment]))

    def test_whole_turn_trimming_and_admission(self):
        c=Conversation(self.text);c.turns=[('旧问题'*15,'旧回答'*15)]*4
        before=list(c.turns)
        tokens,retained,removed=c.prepare('你好',16)
        self.assertLessEqual(len(tokens)+15,256);self.assertGreater(removed,0)
        self.assertEqual(c.turns,before)  # 准备阶段不能提前修改已提交历史。
        with self.assertRaises(ValueError):c.prepare('问题'*1000,64)
        with self.assertRaises(ValueError):c.prepare('',16)
        self.assertEqual(c.turns,before)
        c.commit(retained,'你好','回答');self.assertEqual(c.turns[-1],('你好','回答'))
        c.clear();self.assertEqual(c.turns,[])

    def test_strict_token_prefix_not_text_guess(self):
        self.assertEqual(suffix_for([1,2],[1,2,3]),([3],True))
        self.assertEqual(suffix_for([1,2],[1,3,4]),([1,3,4],False))
        self.assertEqual(suffix_for([1,2],[1,2]),([1,2],False))

    def test_unknown_or_corrupt_manifest_rejected(self):
        # 只复制小型JSON，不能为了负例改共享权重。模型ID、stop或
        # 精度有变都会失去仓库信任锚；不存在目录也不能继续加载tokenizer。
        valid=json.loads((self.directory/'chat-model.json').read_text())
        malformed=[[],{},dict(valid,model_id='another/model'),dict(valid,stop_ids=[0,1]),
                   dict(valid,precision='unknown')]
        missing=dict(valid);missing.pop('model_id');malformed.append(missing)
        with tempfile.TemporaryDirectory(prefix='chat-manifest-') as directory:
            path=Path(directory)/'chat-model.json'
            for value in malformed:
                path.write_text(json.dumps(value))
                with self.assertRaises(ValueError):ModelText(path)


if __name__=='__main__':unittest.main(verbosity=2)
