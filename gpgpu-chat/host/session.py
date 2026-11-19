"""对话策略与GPU生命周期分开。历史按完整轮次保存，取消不提交历史。
重新模板化后用token精确比较KV账本，文本相同不自动意味着token前缀相同。
"""
class Conversation:
    def __init__(self, text, system='你是一个简洁的助手。'):
        self.text = text
        self.system = system
        self.turns = []

    def prepare(self, question, maximum=16, capacity=256):
        if not isinstance(question, str) or not question.strip() or not 1 <= maximum <= 64:
            raise ValueError('请输入非空问题，生成长度须为1–64')
        retained = list(self.turns)
        while True:
            messages = [{'role': 'system', 'content': self.system}]
            for user, assistant in retained:
                messages.extend([{'role': 'user', 'content': user},
                                 {'role': 'assistant', 'content': assistant}])
            messages.append({'role': 'user', 'content': question})
            tokens = self.text.encode(messages)
            if len(tokens) + maximum - 1 <= capacity:
                return tokens, retained, len(self.turns)-len(retained)
            if not retained:
                raise ValueError('最新问题加模板/生成预算已超过上下文，请缩短问题或max_new')
            retained.pop(0)  # 只删完整旧轮次，始终保留system及最新user。

    def commit(self, retained, question, answer):
        self.turns = retained + [(question, answer)]

    def clear(self):
        self.turns.clear()


def suffix_for(ledger, tokens):
    """只支持完整原KV前缀命中；中间分叉必须Reset，不伪造内部KV回退。"""
    if len(tokens) > len(ledger) and tokens[:len(ledger)] == ledger:
        return list(tokens[len(ledger):]), True
    return list(tokens), False
