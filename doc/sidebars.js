// @ts-check

/** @type {import('@docusaurus/plugin-content-docs').SidebarsConfig} */
const sidebars = {
  docs: [
    'intro',
    {
      type: 'category',
      label: '快速开始',
      items: [
        'getting-started/prerequisites',
        'getting-started/build',
        'getting-started/run-deploy',
      ],
    },
    {
      type: 'category',
      label: '架构设计',
      items: [
        'architecture/overview',
        'architecture/message-flow',
        'architecture/gateway-proxy',
        'architecture/task-dispatcher',
        'architecture/rpc-codegen',
        'architecture/router',
        'architecture/data-layer',
        'architecture/configuration',
        'architecture/telemetry',
        'architecture/golang-framework',
      ],
    },
    {
      type: 'category',
      label: '公共组件',
      items: [
        'components/overview',
        'components/dtmq',
        'components/distributed-transaction',
        'components/compliance',
        'components/chat',
        'components/mail',
        'components/item',
        'components/rank',
        'components/orbit',
        'components/friend',
        'components/matching-team',
      ],
    },
    {
      type: 'category',
      label: '服务',
      items: ['services/overview', 'services/auth', 'services/robot'],
    },
    {
      type: 'category',
      label: '开发指南',
      items: [
        'development/overview',
        'development/add-service',
        'development/add-component',
        'development/add-protocol',
        'development/server-config',
        'development/add-rpc-task',
        'development/add-db-table',
        'development/excel-config',
        'development/testing',
        'development/rpc-unit-test',
        'development/atgateway-linux-benchmark',
        'development/libatbus-benchmark',
        'development/libatbus-go-benchmark',
        'development/diagrams',
      ],
    },
    {
      type: 'category',
      label: '技术白皮书',
      items: [
        'whitepaper/overview',
        'whitepaper/wal-replication',
        'whitepaper/distributed-transactions',
        'whitepaper/observability-policy',
        'whitepaper/hpa-controller',
        'whitepaper/metric-driven-scenarios',
      ],
    },
  ],
};

export default sidebars;
