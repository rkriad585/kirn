const vscode = require('vscode');
const { LanguageClient, TransportKind } = require('vscode-languageclient/node');

let client;
function activate(context) {
  const serverOptions = {
    run: { command: 'kirn', args: ['lsp', '--stdio'], transport: TransportKind.stdio },
    debug: { command: 'kirn', args: ['lsp', '--stdio', '--log=/tmp/kirn-lsp-vscode.log'], transport: TransportKind.stdio },
  };
  const clientOptions = { documentSelector: [{ scheme: 'file', language: 'kirn' }] };
  client = new LanguageClient('kirn', 'Kirn Language Server', serverOptions, clientOptions);
  context.subscriptions.push(client.start());
}
function deactivate() { return client ? client.stop() : undefined; }
module.exports = { activate, deactivate };
