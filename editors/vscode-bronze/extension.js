// Starts `bronze debug`, which speaks the Debug Adapter Protocol on stdin and
// stdout.
const vscode = require('vscode');

exports.activate = (context) => {
  const adapters = {
    createDebugAdapterDescriptor(session) {
      const path = vscode.workspace.getConfiguration('bronze').get('path') || 'bronze';
      const settings = session.configuration.bronzeArgs || [];
      return new vscode.DebugAdapterExecutable(path, ['debug', ...settings]);
    },
  };
  const configurations = {
    // F5 with no launch.json: the file being looked at.
    resolveDebugConfiguration(folder, config) {
      const editor = vscode.window.activeTextEditor;
      if (!config.type && !config.request && !config.name && editor) {
        config.type = 'bronze';
        config.request = 'launch';
        config.name = 'Debug this file with bronze';
        config.program = editor.document.fileName;
      }
      if (!config.cwd && folder) config.cwd = folder.uri.fsPath;
      return config;
    },
  };
  context.subscriptions.push(
    vscode.debug.registerDebugAdapterDescriptorFactory('bronze', adapters),
    vscode.debug.registerDebugConfigurationProvider('bronze', configurations),
  );
};

exports.deactivate = () => {};
