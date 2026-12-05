# AI Passport 每日新闻简报（科技 · 国际 · 金融）云端生成服务

基于 GitHub Actions 免费定时运行（每天北京时间 **08:00 / 12:30 / 19:00**），自动抓取科技、国际、金融实时快讯，经大模型总结后通过微软 **Edge-TTS** 合成主播 MP3 音频并发布到 `gh-pages` 分支。

## 3 步部署
1. 将本仓库推送到你的 GitHub 仓库（公开仓库可免费使用 jsDelivr 国内高速 CDN）。
2. *(可选，强烈推荐)* 在仓库 **Settings → Secrets and variables → Actions** 中添加：
   - Secret `LLM_API_KEY`：任意 OpenAI 兼容接口密钥（支持 DeepSeek / 通义千问 / Gemini / OpenAI 等；不填则自动使用规则摘要兜底）。
   - Variable `LLM_API_URL`（默认 `https://api.deepseek.com/v1/chat/completions`）与 `LLM_MODEL`（默认 `deepseek-chat`）。
3. 在 **Actions → Generate Daily News Brief** 手动点击一次 **Run workflow** 验证，发布完成后你的订阅地址为：
   - 国内推荐（jsDelivr CDN）：`https://fastly.jsdelivr.net/gh/<你的用户名>/<仓库名>@gh-pages`
   - 或 GitHub Pages：`https://<你的用户名>.github.io/<仓库名>`

## 在 AI Passport 上配置
连接设备手机配网页，进入 **新闻简报**（`/news`），填入上面的订阅基址即可生效。之后可直接打开「新闻简报」App 收听，或对小智说：
- *“播放今天的新闻简报”*
- *“每天早上 8 点用新闻简报叫我起床”*
